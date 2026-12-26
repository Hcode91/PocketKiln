// PocketKiln PS3 runtime - cellSaveData: the system save data dialogs and their callbacks. There is no dialog here: the
// list functions act as a player who picks the game's own suggestion (its fixed entry, or the new-save slot). Saves live
// on the host under /dev_hdd0/home/00000001/savedata/<dir>/, with the game's system parameters in KILN_PARAM.BIN.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <algorithm>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ps3 {

void hle_register(const char* name, HleFn fn);

namespace {

#define A32(i) ((uint32_t)c->r[3 + (i)])
#define HLE(name) uint64_t name(PPU* c)

constexpr uint32_t ERR_CBRESULT = 0x8002B401, ERR_PARAM = 0x8002B404, ERR_NODATA = 0x8002B40B;
constexpr uint32_t RET_CANCEL = 1;
constexpr int OK_NEXT = 0, OK_LAST = 1, OK_LAST_NOCONFIRM = 2;
constexpr uint32_t PARAM_SIZE = 0x610;   // CellSaveDataSystemFileParam
const char* PARAM_FILE = "KILN_PARAM.BIN";

std::string root() { return host_path("/dev_hdd0/home/00000001/savedata"); }
std::string dir_path(const std::string& d) { return root() + "/" + d; }
void mkdirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); ++i)
        if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}
bool is_dir(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }

// CellSaveDataCBResult, the callbacks' first argument: {result, progressBarInc, errNeedSizeKB, invalidMsg*, userdata*}. The
// last is what the game gave the call for itself: inFAMOUS keeps all it knows of its save there.

// scratch guest memory for the structures handed to the callbacks, one block per thread
uint32_t scratch() {
    thread_local uint32_t blk = 0;
    if (!blk) blk = mem_alloc_hle(0x3000, 16);
    memset(mem(blk), 0, 0x3000);
    return blk;
}

std::vector<std::string> prefixes(uint32_t setList) {
    std::vector<std::string> out;
    std::string p = setList ? rstr(r32(setList + 8), 256) : "";
    size_t s = 0;
    for (size_t i = 0; i <= p.size(); ++i)
        if (i == p.size() || p[i] == '|') { out.push_back(p.substr(s, i - s)); s = i + 1; }
    return out;
}
std::vector<std::string> find_saves(uint32_t setList) {
    std::vector<std::string> names;
    auto pre = prefixes(setList);
    if (DIR* d = opendir(root().c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == ".." || !is_dir(dir_path(n))) continue;
            for (auto& p : pre)
                if (n.compare(0, p.size(), p) == 0) { names.push_back(n); break; }
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names;
}
void read_param(const std::string& d, uint32_t out) {
    memset(mem(out), 0, PARAM_SIZE);
    int fd = open((dir_path(d) + "/" + PARAM_FILE).c_str(), O_RDONLY);
    if (fd >= 0) { ssize_t n = read(fd, mem(out), PARAM_SIZE); (void)n; close(fd); }
}
void write_param(const std::string& d, uint32_t in) {
    mkdirs(dir_path(d));
    int fd = open((dir_path(d) + "/" + PARAM_FILE).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { ssize_t n = write(fd, mem(in), PARAM_SIZE); (void)n; close(fd); }
}

// CellSaveDataListGet {dirNum, dirListNum, dirList*} with CellSaveDataDirList {dirName[32], listParam[8], reserved[8]}
void fill_list(uint32_t listGet, uint32_t setBuf, const std::vector<std::string>& saves) {
    uint32_t max = r32(setBuf), buf = r32(setBuf + 0x24), size = r32(setBuf + 0x20);
    uint32_t n = std::min<uint32_t>({(uint32_t)saves.size(), max, size / 48});
    uint32_t param = scratch() + 0x2000;
    for (uint32_t i = 0; i < n; ++i) {
        memset(mem(buf + 48 * i), 0, 48);
        wstr(buf + 48 * i, saves[i], 32);
        read_param(saves[i], param);
        memcpy(mem(buf + 48 * i + 32), mem(param + 0x508), 8);   // listParam
    }
    w32(listGet, (uint32_t)saves.size());
    w32(listGet + 4, n);
    w32(listGet + 8, buf);
}

// the stat callback, then the file callback until the game is done
uint32_t run_save(const char* what, bool saving, const std::string& d, uint32_t setBuf, uint32_t funcStat, uint32_t funcFile, uint32_t user) {
    std::string path = dir_path(d);
    bool exists = is_dir(path);
    uint32_t blk = scratch();
    uint32_t res = blk, get = blk + 0x40, set = blk + 0x700, fget = blk + 0x740, fset = blk + 0x7C0;
    w32(res + 16, user);
    // CellSaveDataStatGet
    w32(get, 20 * 1024 * 1024);
    w32(get + 4, exists ? 0 : 1);
    wstr(get + 0x20, d, 32);
    if (exists) read_param(d, get + 0x40);
    uint32_t buf = r32(setBuf + 0x24), fmax = std::min<uint32_t>(r32(setBuf + 4), r32(setBuf + 0x20) / 56), files = 0, listed = 0;
    if (exists) {
        if (DIR* dd = opendir(path.c_str())) {
            while (dirent* e = readdir(dd)) {
                std::string n = e->d_name;
                struct stat st;
                if (n == PARAM_FILE || stat((path + "/" + n).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
                if (listed < fmax) {
                    uint32_t f = buf + 56 * listed++;
                    memset(mem(f), 0, 56);
                    w32(f, n == "ICON0.PNG" ? 2 : n == "ICON1.PAM" ? 3 : n == "PIC1.PNG" ? 4 : n == "SND0.AT3" ? 5 : 1);
                    w64(f + 8, st.st_size);
                    w64(f + 16, st.st_atime); w64(f + 24, st.st_mtime); w64(f + 32, st.st_ctime);
                    wstr(f + 40, n, 13);
                }
                ++files;
            }
            closedir(dd);
        }
    }
    w32(get + 0x654, 1024); w32(get + 0x658, 64);
    w32(get + 0x65C, files); w32(get + 0x660, listed); w32(get + 0x664, buf);
    log("%s '%s' (%s)", what, d.c_str(), exists ? "exists" : "new");
    call_guest(funcStat, {res, get, set});
    int r = (int32_t)r32(res);
    if (r < 0) { log("%s: stat callback answered %d", what, r); return ERR_CBRESULT; }
    if (uint32_t p = r32(set)) {
        if ((r32(set + 4) & 0xFF) == 1 && exists)   // re-create: delete what was there
            if (DIR* dd = opendir(path.c_str())) {
                while (dirent* e = readdir(dd)) unlink((path + "/" + e->d_name).c_str());
                closedir(dd);
            }
        write_param(d, p);
    }
    if (r == OK_LAST || r == OK_LAST_NOCONFIRM) return CELL_OK;
    for (int step = 0; step < 4096; ++step) {
        w32(res, 0);
        memset(mem(fset), 0, 0x40);
        call_guest(funcFile, {res, fget, fset});
        r = (int32_t)r32(res);
        if (r < 0) { log("%s: file callback answered %d", what, r); return ERR_CBRESULT; }
        if (r == OK_LAST || r == OK_LAST_NOCONFIRM) break;
        uint32_t op = r32(fset), type = r32(fset + 8);
        std::string name = type == 2 ? "ICON0.PNG" : type == 3 ? "ICON1.PAM" : type == 4 ? "PIC1.PNG" : type == 5 ? "SND0.AT3"
                                                                                              : rstr(r32(fset + 28), 64);
        uint32_t off = r32(fset + 32), sz = std::min(r32(fset + 36), r32(fset + 40)), fb = r32(fset + 44);
        std::string fp = path + "/" + name;
        int64_t done = 0;
        if (op == 0) {   // read
            int fd = open(fp.c_str(), O_RDONLY);
            if (fd < 0) log("%s: no file %s", what, name.c_str());
            else { done = pread(fd, mem(fb), sz, off); close(fd); }
        } else if (op == 1 || op == 3) {   // write (op 3 keeps the rest of the file)
            mkdirs(path);
            int fd = open(fp.c_str(), O_WRONLY | O_CREAT | (op == 1 ? O_TRUNC : 0), 0644);
            if (fd >= 0) { done = pwrite(fd, mem(fb), sz, off); close(fd); }
        } else if (op == 2) {
            unlink(fp.c_str());
        }
        w32(fget, (uint32_t)std::max<int64_t>(done, 0));   // excSize
    }
    (void)saving;
    return CELL_OK;
}

// (version, setList, setBuf, funcList, funcStat, funcFile, container, userdata)
uint32_t list_call(PPU* c, bool saving) {
    uint32_t setList = A32(1), setBuf = A32(2), funcList = A32(3), funcStat = A32(4), funcFile = A32(5);
    if (!setList || !setBuf || !funcList || !funcStat || !funcFile) return ERR_PARAM;
    auto saves = find_saves(setList);
    uint32_t blk = scratch();
    uint32_t res = blk, get = blk + 0x40, set = blk + 0x100;
    fill_list(get, setBuf, saves);
    w32(res + 16, A32(7));
    call_guest(funcList, {res, get, set});
    int r = (int32_t)r32(res);
    if (r < 0) { log("save data list: callback answered %d", r); return ERR_CBRESULT; }
    // ListSet {focusPosition, focusDirName*, fixedListNum, fixedList*, newData*}: take what a player would most likely pick
    std::string pick;
    if (r32(set + 8) && r32(set + 12)) pick = rstr(r32(set + 12), 32);
    else if (uint32_t fn = r32(set + 4)) pick = rstr(fn, 32);
    if (pick.empty() && saving && r32(set + 16)) pick = rstr(r32(r32(set + 16) + 4), 32);
    if (pick.empty() && !saves.empty() && !saving) pick = saves[0];
    if (pick.empty()) {
        log("save data list: nothing to %s, as if the player backed out", saving ? "save to" : "load");
        return RET_CANCEL;
    }
    return run_save(saving ? "save data save" : "save data load", saving, pick, setBuf, funcStat, funcFile, A32(7));
}
HLE(cellSaveDataListLoad2) { return list_call(c, false); }
HLE(cellSaveDataListSave2) { return list_call(c, true); }

// (version, errDialog, setList, setBuf, funcFixed, funcStat, funcFile, container, userdata)
HLE(cellSaveDataListAutoLoad) {
    uint32_t setList = A32(2), setBuf = A32(3), funcFixed = A32(4), funcStat = A32(5), funcFile = A32(6);
    if (!setList || !setBuf || !funcFixed || !funcStat || !funcFile) return ERR_PARAM;
    auto saves = find_saves(setList);
    uint32_t blk = scratch();
    uint32_t res = blk, get = blk + 0x40, set = blk + 0x100;
    fill_list(get, setBuf, saves);
    const uint32_t user = (uint32_t)r64((uint32_t)c->r[1] + 0x70);   // (the ninth argument: on the stack)
    w32(res + 16, user);
    call_guest(funcFixed, {res, get, set});
    int r = (int32_t)r32(res);
    if (r < 0) { log("save data auto load: fixed callback answered %d", r); return ERR_CBRESULT; }
    std::string d = r32(set) ? rstr(r32(set), 32) : "";
    if (d.empty()) return ERR_PARAM;
    if (!is_dir(dir_path(d)) && A32(1)) log("save data auto load: '%s' not there yet", d.c_str());
    return run_save("save data auto load", false, d, setBuf, funcStat, funcFile, user);
}
// (version, dirName, errDialog, setBuf, funcStat, funcFile, container, userdata)
HLE(cellSaveDataAutoSave2) {
    std::string d = rstr(A32(1), 32);
    if (d.empty() || !A32(3) || !A32(4) || !A32(5)) return ERR_PARAM;
    return run_save("save data auto save", true, d, A32(3), A32(4), A32(5), A32(7));
}
HLE(cellSaveDataAutoLoad2) {
    std::string d = rstr(A32(1), 32);
    if (d.empty() || !A32(3) || !A32(4) || !A32(5)) return ERR_PARAM;
    if (!is_dir(dir_path(d))) { (void)ERR_NODATA; }
    return run_save("save data auto load", false, d, A32(3), A32(4), A32(5), A32(7));
}

}  // namespace

void savedata_register() {
    hle_register("cellSaveDataListLoad2", cellSaveDataListLoad2);
    hle_register("cellSaveDataListSave2", cellSaveDataListSave2);
    hle_register("cellSaveDataListAutoLoad", cellSaveDataListAutoLoad);
    hle_register("cellSaveDataAutoSave2", cellSaveDataAutoSave2);
    hle_register("cellSaveDataAutoLoad2", cellSaveDataAutoLoad2);
}

}  // namespace ps3
