// PocketKiln - the Corona SDK host (see corona_game.h).
#include "corona_game.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace po {

static uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
static int64_t now_us() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ll + t.tv_nsec / 1000; }
static const char *kShim = "com/ansca/corona/JavaToNativeShim";

// ---- the manifest's <meta-data>, from Android's binary XML

static std::map<std::string, std::string> manifest_meta(const std::vector<uint8_t> &x) {
    std::map<std::string, std::string> out;
    auto u16 = [&](size_t p) -> uint32_t { return p + 2 <= x.size() ? x[p] | x[p + 1] << 8 : 0; };
    auto u32 = [&](size_t p) -> uint32_t { return u16(p) | u16(p + 2) << 16; };
    std::vector<std::string> s;
    for (size_t p = 8; p + 8 <= x.size();) {
        uint32_t type = u16(p), size = u32(p + 4);
        if (size < 8) break;
        if (type == 1) {
            uint32_t n = u32(p + 8), base = static_cast<uint32_t>(p) + u32(p + 20);
            bool utf8 = u32(p + 16) & 0x100;
            for (uint32_t i = 0; i < n && p + 28 + i * 4 < x.size(); i++) {
                size_t q = base + u32(p + 28 + i * 4);
                std::string t;
                if (q + 4 < x.size()) {
                    if (utf8) {
                        q += x[q] & 0x80 ? 2 : 1;
                        uint32_t len = x[q] & 0x80 ? (x[q] & 0x7f) << 8 | x[q + 1] : x[q];
                        q += x[q] & 0x80 ? 2 : 1;
                        for (uint32_t k = 0; k < len && q + k < x.size(); k++) t += static_cast<char>(x[q + k]);
                    } else {
                        uint32_t len = u16(q);
                        for (uint32_t k = 0; k < len; k++) { uint32_t ch = u16(q + 2 + k * 2); t += ch < 0x80 ? static_cast<char>(ch) : '?'; }
                    }
                }
                s.push_back(t);
            }
        } else if (type == 0x102) {
            auto name = [&](uint32_t i) { return i < s.size() ? s[i] : std::string(); };
            if (name(u32(p + 20)) == "meta-data") {
                std::string key, value;
                uint32_t start = u16(p + 24), step = u16(p + 26), n = u16(p + 28);
                for (uint32_t i = 0; i < n; i++) {
                    size_t a = p + 16 + start + i * step;
                    std::string v = u32(a + 8) != 0xffffffff ? name(u32(a + 8)) : std::to_string(u32(a + 16));
                    if (name(u32(a + 4)) == "name") key = v;
                    if (name(u32(a + 4)) == "value") value = v;
                }
                out[key] = value;
            }
        }
        p += size;
    }
    return out;
}

// ---- pictures

// A picture's size from its first bytes (PNG, JPEG), without decoding it.
static bool picture_size(const std::vector<uint8_t> &d, int &w, int &h) {
    if (d.size() > 24 && !std::memcmp(d.data(), "\x89PNG", 4)) {
        auto be = [&](size_t p) { return d[p] << 24 | d[p + 1] << 16 | d[p + 2] << 8 | d[p + 3]; };
        w = be(16);
        h = be(20);
        return w > 0 && h > 0;
    }
    if (d.size() > 4 && d[0] == 0xff && d[1] == 0xd8)
        for (size_t p = 2; p + 9 < d.size() && d[p] == 0xff;) {
            uint8_t m = d[p + 1];
            if (m == 0xff) { p++; continue; }
            if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
                h = d[p + 5] << 8 | d[p + 6];
                w = d[p + 7] << 8 | d[p + 8];
                return w > 0 && h > 0;
            }
            p += 2 + (d[p + 2] << 8 | d[p + 3]);
        }
    return false;
}

uint64_t CoronaGame::copy_bitmap(uint64_t target, const UnityPlatform::Picture &p, bool alpha, float scale) {
    JRef b = java_->instance("android/graphics/Bitmap");
    int bytes = p.alpha_only ? 1 : 4;
    uint32_t size = static_cast<uint32_t>(p.width * p.height * bytes);
    b->num["width"] = static_cast<uint64_t>(p.width);
    b->num["height"] = static_cast<uint64_t>(p.height);
    b->num["stride"] = static_cast<uint64_t>(p.width * bytes);
    b->num["format"] = p.alpha_only ? 8 : 1;  // A_8, RGBA_8888
    b->data = rt.malloc(size + 16);
    std::memcpy(rt.mem.host(b->data), p.pixels.data(), std::min<size_t>(size, p.pixels.size()));
    uint64_t r = shim("nativeCopyBitmap", {static_cast<uint32_t>(target), static_cast<uint32_t>(target >> 32), java_->local(b), fbits(scale), 0, alpha});
    rt.free(b->data);
    b->data = 0;
    return r & 0xff;
}

bool CoronaGame::load_bitmap(JCall &c) {
    std::string name = c.str(1);
    uint64_t target = c.n[2];
    bool alpha = c.i(3), info = c.i(6);
    int max_w = c.i(4), max_h = c.i(5), w = 0, h = 0;
    if (name.empty() || !target) return false;
    std::vector<uint8_t> d = file(name);
    if (d.empty()) { rt.log("the game has no picture %s", name.c_str()); return false; }
    bool known = picture_size(d, w, h);
    UnityPlatform::Picture p;
    if (!known) {
        if (!platform.decode_picture || !platform.decode_picture(d, 1, p)) return false;
        w = p.width;
        h = p.height;
    }
    int limit = max_w > 0 && max_h > 0 ? std::min(max_w, max_h) : std::max(max_w, max_h), sample = 1;
    while (limit > 0 && static_cast<float>(std::max(w, h)) / static_cast<float>(sample) > static_cast<float>(limit)) sample *= 2;
    if (info) {
        int sw = (w + sample - 1) / sample, sh = (h + sample - 1) / sample;
        return shim("nativeCopyBitmapInfo", {static_cast<uint32_t>(target), static_cast<uint32_t>(target >> 32), static_cast<uint32_t>(sw), static_cast<uint32_t>(sh),
                                             fbits(static_cast<float>(sw) / static_cast<float>(w)), 0}) & 0xff;
    }
    if (known || sample > 1)
        if (!platform.decode_picture || !platform.decode_picture(d, sample, p)) { rt.log("the picture %s can't be read", name.c_str()); return false; }
    return copy_bitmap(target, p, alpha, static_cast<float>(p.width) / static_cast<float>(w));
}

// ---- files

std::vector<uint8_t> CoronaGame::file(const std::string &path) {
    if (path.empty()) return {};
    if (path[0] != '/') return apk_->has("assets/" + path) ? apk_->read("assets/" + path) : std::vector<uint8_t>();
    std::vector<uint8_t> d;
    if (FILE *f = std::fopen(map_path(path).c_str(), "rb")) {
        uint8_t b[65536];
        for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) d.insert(d.end(), b, b + n);
        std::fclose(f);
    }
    return d;
}

std::string CoronaGame::on_disk(const std::string &asset) {
    if (asset.empty() || asset[0] == '/') return asset;
    if (!apk_->has("assets/" + asset) || asset.find("..") != std::string::npos) return "";
    std::string out = dir_ + "/files/coronaResources/" + asset;
    std::vector<uint8_t> d = apk_->read("assets/" + asset);
    struct stat st{};
    if (::stat(out.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) == d.size()) return out;
    for (size_t p = dir_.size() + 1; (p = out.find('/', p)) != std::string::npos; p++) ::mkdir(out.substr(0, p).c_str(), 0755);
    FILE *f = std::fopen(out.c_str(), "wb");
    bool ok = f && std::fwrite(d.data(), 1, d.size(), f) == d.size();
    if (f && std::fclose(f)) ok = false;
    return ok ? out : "";
}

// ---- the game's Lua

uint64_t CoronaGame::shim(const char *name, std::vector<uint32_t> args, JRef *object) {
    if (!bridge_ || !java_->has_native(kShim, name)) return 0;
    args.insert(args.begin(), {static_cast<uint32_t>(bridge_), static_cast<uint32_t>(bridge_ >> 32)});
    return java_->call_native(main_->cpu(), kShim, name, nullptr, args, object);
}
uint64_t CoronaGame::lua(const char *fn, const std::vector<uint32_t> &args) {
    gaddr f = rt.symbol(fn);
    if (!f || !lua_) return 0;
    std::vector<uint32_t> a = args;
    a.insert(a.begin(), lua_);
    return main_->cpu().call(f, a);
}
void CoronaGame::lua_string(const std::string &s) {
    gaddr p = rt.strdup(s);
    lua("lua_pushstring", {p});
    rt.free(p);
}
void CoronaGame::lua_number(double v) {
    uint64_t u;
    std::memcpy(&u, &v, 8);
    lua("lua_pushnumber", {0, static_cast<uint32_t>(u), static_cast<uint32_t>(u >> 32)});  // the number goes in an even pair
}
bool CoronaGame::lua_run(const std::string &code, const char *name, int results, gaddr argument) {
    gaddr p = rt.strdup(code), n = rt.strdup(name);
    uint32_t bad = static_cast<uint32_t>(lua("luaL_loadbuffer", {p, static_cast<uint32_t>(code.size()), n}));
    if (!bad && argument) lua("lua_pushcclosure", {argument, 0});
    if (!bad) bad = static_cast<uint32_t>(lua("lua_pcall", {argument != 0, static_cast<uint32_t>(results), 0}));
    rt.free(p);
    rt.free(n);
    if (!bad) return true;
    gaddr e = static_cast<gaddr>(lua("lua_tolstring", {static_cast<uint32_t>(-1), 0}));
    rt.log("Lua (%s): %s", name, e ? rt.read_string(e).c_str() : "error");
    lua("lua_settop", {static_cast<uint32_t>(-2)});
    return false;
}

// GameStick's service. Its saves are kept with the game's other files; achievements are remembered and reported; the
// shop, score tables and downloads are gone, and say so.
static const char *kGameStick = R"LUA(
local M = {}
local unlocked = ...
local kept
local function path(n) return system.pathForFile("gamestick_" .. n, system.DocumentsDirectory) end
local function read(n) local f = io.open(path(n), "rb"); if not f then return nil end; local s = f:read("*a"); f:close(); return s end
local function write(n, s) local f = io.open(path(n), "wb"); if not f then return false end; f:write(s); f:close(); return true end
local function done()
    if not kept then kept = {}; for id in (read("achievements") or ""):gmatch("[^\n]+") do kept[#kept + 1] = id; kept[id] = true end end
    return kept
end
local function answer(listener, event)
    if type(listener) == "function" then timer.performWithDelay(1, function() listener(event) end) end
end
local function id(t) return type(t) == "table" and tonumber(t.requestID) or 0 end
function M.init() end
function M.show() end
function M.CancelDownload() end
function M.SaveState(t, l)
    if write("state", tostring(t.data)) then answer(l, {name = "SaveState", id = id(t)})
    else answer(l, {isError = true, name = "Game_SaveState", message = "Not saved", id = id(t)}) end
end
function M.LoadState(t, l)
    local s = read("state")
    if s then answer(l, {name = "LoadState", input = s, id = id(t)})
    else answer(l, {isError = true, name = "Game_LoadState", message = "No state found", id = 0}) end
end
function M.SetAchievementComplete(t, l)
    local k, a = done(), tostring(t.achievementID)
    if not k[a] then
        k[a] = true; k[#k + 1] = a
        write("achievements", table.concat(k, "\n"))
        unlocked(a)
    end
    answer(l, {name = "SetAchievementComplete", id = id(t)})
end
function M.GetAllAchievements(t, l)
    local d = {}
    for i, a in ipairs(done()) do d[i] = {id = tonumber(a) or a, name = a, description = "", type = "", fileName = "", fileUrl = "", completed = true, xpValue = 0} end
    answer(l, {name = "GetAllAchievements", id = id(t), data = d, count = #d})
end
function M.AnalyticsGameEvent(t, l) answer(l, {name = "AnalyticsGameEvent", id = id(t)}) end
local offline = {IAPGetItemsForPurchase = "InAppPurchase_GetItemsForPurchase", IAPGetPurchasedItemURL = "InAppPurchase_GetPurchasedItemURL",
    IAPGetPurchasedItems = "InAppPurchase_GetPurchasedItems", IAPPurchaseItem = "InAppPurchase_PurchaseItem", LBGetNearest = "LeaderBoard_GetNearest",
    LBGetRange = "LeaderBoard_GetRange", LBGetTop50 = "LeaderBoard_GetTop50", LBSaveScore = "LeaderBoard_SaveScore",
    DownloadPackage = "DownloadPackage", DownloadResource = "DownloadResource"}
for name, long in pairs(offline) do
    M[name] = function(t, l) answer(l, {isError = true, name = long, message = "No connection", id = id(t)}) end
end
return function() package.loaded["plugin.gamestick"] = M; return M end
)LUA";

// Corona's network library: every request fails, as it does on a phone without a connection.
static const char *kNetwork = R"LUA(
local M = {}
local function fails(event, listener)
    if type(listener) ~= "function" and type(listener) ~= "table" then return end
    timer.performWithDelay(1, function()
        if type(listener) == "function" then listener(event) elseif listener.networkRequest then listener:networkRequest(event) end
    end)
end
local function event(url) return {name = "networkRequest", isError = true, phase = "ended", status = -1, url = url, response = "No connection", responseHeaders = {}} end
function M.request(url, method, listener) fails(event(url), type(method) == "string" and listener or listener or method); return {} end
function M.download(url, method, listener) fails(event(url), listener); return {} end
function M.upload(url, method, listener) fails(event(url), listener); return {} end
function M.cancel() end
function M.canDetectNetworkStatusChanges() return false end
M.canDetectNetworkStatusChanges = false
function M.setStatusListener() end
return function() package.loaded["network"] = M; return M end
)LUA";

// ---- start

bool CoronaGame::start() {
    Cpu &c = main_->cpu();
    if (apk_->has("AndroidManifest.xml")) meta_ = manifest_meta(apk_->read("AndroidManifest.xml"));
    for (const char *d : {"/files/coronaResources", "/files/Documents", "/files/Temp", "/files/Caches", "/files/obb", "/lib"}) ::mkdir((dir_ + d).c_str(), 0755);
    try {
        for (const char *lib : {"liblua.so", "libjnlua5.1.so", "libopenal.so", "libmpg123.so", "libvorbisidec.so", "libalmixer.so", "libcorona.so"}) {
            uint32_t h = open_library(lib, c);
            if (!h) {
                if (std::string(lib) == "libcorona.so" || std::string(lib) == "liblua.so") { rt.stop(StopReason::Exit, std::string("this game has no 32-bit ") + lib); return false; }
                continue;
            }
            if (gaddr f = rt.modules[h - 0x7F000001].find("JNI_OnLoad")) c.call(f, {java_->vm(), 0});
        }
        // Lua looks for its modules as files (libads.so, liblicensing.so, ...): empty ones say they're there, dlopen finds the real ones
        for (auto &n : apk_->names())
            if (n.rfind("lib/", 0) == 0 && n.find("/lib") != std::string::npos)
                if (FILE *f = std::fopen((dir_ + "/lib/" + n.substr(n.find_last_of('/') + 1)).c_str(), "ab")) std::fclose(f);
    } catch (const std::exception &e) {
        rt.stop(StopReason::Exit, std::string("can't load the game's engine: ") + e.what());
        return false;
    }
    if (rt.stop_reason != StopReason::None) return false;
    if (!java_->has_native(kShim, "nativeInit") || !java_->has_native(kShim, "nativeCopyBitmap")) {
        rt.stop(StopReason::Exit, "this Corona game's start-up isn't one PocketKiln knows");
        return false;
    }
    runtime_ = java_->instance("com/ansca/corona/CoronaRuntime");
    bridge_ = java_->call_native(c, kShim, "nativeInit", nullptr, {java_->local(runtime_)});
    if (java_->has_native(kShim, "nativeGetVersion")) {
        JRef v;
        java_->call_native(c, kShim, "nativeGetVersion", nullptr, {}, &v);
        rt.log("Corona %s", v ? v->text.c_str() : "?");
    }
    return rt.stop_reason == StopReason::None && bridge_;
}

void CoronaGame::surface(bool available, int width, int height) {
    if (!available) {
        if (surface_ok_ && egl.detach) egl.detach();
        surface_ok_ = false;
        return;
    }
    egl.width = width;
    egl.height = height;
    if (egl.attach && !egl.attach()) { rt.stop(StopReason::Exit, "the game's window could not be opened"); return; }
    if (!context_) shim("nativeUnloadResources");  // the context outlives the window, so its pictures stay loaded
    context_ = true;
    resize(width, height);
    surface_ok_ = true;
}
void CoronaGame::resize(int width, int height) {
    bool again = resumed_ && (width != egl.width || height != egl.height);
    egl.width = width;
    egl.height = height;
    std::string f = dir_ + "/files";
    shim("nativeResize", {str(package), str(f + "/Documents"), str(f + "/Temp"), str(f + "/Caches"), str(dir_ + "/cache"), str(f + "/obb"),
                          static_cast<uint32_t>(width), static_cast<uint32_t>(height), width >= height ? 2u : 1u, 0});
    if (again) shim("nativeResizeEvent");
}

void CoronaGame::resume() {
    if (running_) return;
    running_ = true;
    if (resumed_) media("resume_all", 0);
    shim("nativeResume");
    resumed_ = true;
    next_us_ = 0;
}
void CoronaGame::pause() {
    if (!running_) return;
    if (resumed_) {
        shim("nativePause");
        media("pause_all", 0);
    }
    prefs_save();
    running_ = false;
}

bool CoronaGame::frame() {
    run_queue();
    if (quit_ || rt.stop_reason != StopReason::None) return false;
    if (!running_ || !surface_ok_) return true;
    int64_t t = now_us();
    if (next_us_ && t < next_us_ - 500) usleep(static_cast<useconds_t>(std::min<int64_t>(next_us_ - t, 50000)));
    t = now_us();
    next_us_ = !next_us_ || t - next_us_ > 100000 ? t + interval_us_ : next_us_ + interval_us_;
    shim("nativeRender");
    if (swap_ && egl.present) egl.present();
    swap_ = false;
    return !quit_ && rt.stop_reason == StopReason::None;
}

void CoronaGame::video_finished() {
    post([this] {
        video_ = false;
        shim("nativeVideoEndCallback", {static_cast<uint32_t>(video_listener_)});
    });
}

// ---- input

void CoronaGame::touch(int action, int index, const std::vector<Touch> &pts, int64_t time) {
    post([=, this] {
        if (!resumed_ || pts.empty()) return;
        float sx = view_w_ ? static_cast<float>(egl.width) / static_cast<float>(view_w_) : 1, sy = view_h_ ? static_cast<float>(egl.height) / static_cast<float>(view_h_) : 1;
        struct Change { int id, phase; Finger f; };
        std::vector<Change> changes;
        auto at = [&](const Touch &p) { return std::pair<int, int>(static_cast<int>(p.x * sx), static_cast<int>(p.y * sy)); };
        if (action == 0) fingers_.clear();
        if (action == 0 || action == 5) {
            const Touch &p = pts[static_cast<size_t>(action == 0 ? 0 : index) % pts.size()];
            if (action == 5 && !multitouch_) return;
            auto [x, y] = at(p);
            fingers_[p.id] = {x, y, x, y};
            changes.push_back({p.id, 0, fingers_[p.id]});
            taps_ = action == 5 || std::abs(x - tap_x_) > 40 || std::abs(y - tap_y_) > 40 || time - tap_time_ > 500 ? 0 : taps_;
        } else {
            int phase = action == 2 ? 1 : action == 3 ? 4 : 3;
            for (size_t i = 0; i < pts.size(); i++) {
                auto it = fingers_.find(pts[i].id);
                if (it == fingers_.end() || (action == 6 && static_cast<int>(i) != index)) continue;
                auto [x, y] = at(pts[i]);
                if (phase == 1 && x == it->second.x && y == it->second.y) continue;
                it->second.x = x;
                it->second.y = y;
                changes.push_back({pts[i].id, phase, it->second});
                if (phase != 1) fingers_.erase(it);
            }
        }
        if (changes.empty()) return;
        auto send = [&](const char *fn, const Change &c) {
            shim(fn, {static_cast<uint32_t>(c.f.x), static_cast<uint32_t>(c.f.y), static_cast<uint32_t>(c.f.x0), static_cast<uint32_t>(c.f.y0), static_cast<uint32_t>(c.phase), 0,
                      static_cast<uint32_t>(time), static_cast<uint32_t>(time >> 32), static_cast<uint32_t>(c.id + 1)});
        };
        if (multitouch_) {
            shim("nativeMultitouchEventBegin");
            for (auto &c : changes) send("nativeMultitouchEventAdd", c);
            shim("nativeMultitouchEventEnd");
        } else send("nativeTouchEvent", changes[0]);
        const Change &c = changes[0];
        if (action == 1 && std::abs(c.f.x - c.f.x0) <= 40 && std::abs(c.f.y - c.f.y0) <= 40) {
            taps_++;
            tap_x_ = c.f.x;
            tap_y_ = c.f.y;
            tap_time_ = time;
            shim("nativeTapEvent", {static_cast<uint32_t>(c.f.x), static_cast<uint32_t>(c.f.y), static_cast<uint32_t>(taps_)});
        }
    });
}

// A d-pad can come as keys, as movements or as both: only changes go on.
void CoronaGame::send_key(int device, int code, bool down) {
    if (!(down ? held_.insert({device, code}).second : held_.erase({device, code}) > 0)) return;
    auto it = device_no_.find(device);
    bool used = shim("nativeKeyEvent", {static_cast<uint32_t>(it == device_no_.end() ? 0 : it->second), down ? 0u : 1u, static_cast<uint32_t>(code), 0, 0, 0}) & 0xff;
    if (!used && code == 4 && !down && !device) quit_ = true;  // what Android does with Back when the game doesn't want it
}
void CoronaGame::key(int device, int action, int code, int, int repeat, int64_t) {
    if (repeat || action > 1) return;
    post([=, this] { if (resumed_) send_key(device, code, action == 0); });
}

// Corona's number for an axis of Android's.
static uint32_t axis_type(int a) {
    static const std::map<int, uint32_t> k = {{0, 1}, {1, 2}, {11, 3}, {12, 4}, {13, 5}, {14, 6}, {15, 11}, {16, 12}, {17, 13}, {18, 14}, {22, 15}, {23, 16}, {21, 17}, {20, 18}, {19, 19}};
    auto it = k.find(a);
    return it != k.end() ? it->second : a >= 32 && a < 48 ? static_cast<uint32_t>(a - 1) : 0;
}

void CoronaGame::joystick(int device, const std::vector<std::pair<int, float>> &axes, int64_t) {
    post([=, this] {
        auto it = device_no_.find(device);
        if (!resumed_ || it == device_no_.end()) return;
        auto &have = known_[device].axes;
        for (auto &a : axes)
            for (size_t i = 0; i < have.size(); i++) {
                if (have[i].axis != a.first) continue;
                float &was = axis_[{device, a.first}];
                if (was == a.second) break;
                // Android makes arrow keys of the d-pad for a game that doesn't take its movements
                if (a.first == 15 || a.first == 16)
                    for (int dir : {-1, 1}) {
                        bool held = was * static_cast<float>(dir) > 0.5f, hold = a.second * static_cast<float>(dir) > 0.5f;
                        int code = a.first == 15 ? (dir < 0 ? 21 : 22) : (dir < 0 ? 19 : 20);
                        if (held != hold) send_key(device, code, hold);
                    }
                was = a.second;
                shim("nativeAxisEvent", {static_cast<uint32_t>(it->second), static_cast<uint32_t>(i), fbits(a.second)});
                break;
            }
    });
}

// Tells the engine about a controller: name, kind and axes.
void CoronaGame::describe(int device) {
    const UnityPad &p = known_[device];
    uint32_t no = static_cast<uint32_t>(device_no_[device]);
    bool here = false;
    { std::lock_guard<std::mutex> lk(mx_); for (auto &q : pads_) here |= q.id == device; }
    shim("nativeUpdateInputDevice", {no, static_cast<uint32_t>(device), (p.sources & 0x01000010) == 0x01000010 ? 7u : 8u, str(p.descriptor), str(p.name), str(p.name), 0, here});
    shim("nativeClearInputDeviceAxes", {no});
    for (auto &a : p.axes) shim("nativeAddInputDeviceAxis", {no, axis_type(a.axis), fbits(a.min), fbits(a.max), fbits(std::max(a.flat, a.fuzz)), 1});
}

void CoronaGame::pads(const std::vector<UnityPad> &p) {
    std::vector<UnityPad> before;
    { std::lock_guard<std::mutex> lk(mx_); before = pads_; }
    UnityGame::pads(p);
    post([=, this] {
        std::set<int> changed;
        auto in = [](const std::vector<UnityPad> &l, int id) { return std::any_of(l.begin(), l.end(), [&](const UnityPad &q) { return q.id == id; }); };
        for (auto &q : p) {
            if (!device_no_.count(q.id)) device_no_[q.id] = static_cast<int>(device_no_.size()) + 1;
            known_[q.id] = q;
            if (!in(before, q.id)) changed.insert(q.id);
        }
        for (auto &q : before) if (!in(p, q.id)) changed.insert(q.id);
        if (!resumed_) return;
        for (int id : changed) {
            describe(id);
            shim("nativeInputDeviceStatusEvent", {static_cast<uint32_t>(device_no_[id]), 1, 0});
        }
    });
}

void CoronaGame::alert_result(int button) { post([=, this] { shim("nativeAlertCallback", {static_cast<uint32_t>(button), button < 0}); }); }

// ---- the questions the engine asks

int CoronaGame::system_info(const std::string &key) {
    double dpi = platform.dpi;
    if (key == "appName") lua_string(package);
    else if (key == "appVersionString") lua_string(version_name);
    else if (key == "androidAppVersionCode") lua_number(version_code);
    else if (key == "androidAppPackageName") lua_string(package);
    else if (key == "androidDisplayDensityName") lua_string(dpi <= 120 ? "ldpi" : dpi <= 160 ? "mdpi" : dpi <= 240 ? "hdpi" : dpi <= 320 ? "xhdpi" : "xxhdpi");
    else if (key == "androidDisplayApproximateDpi" || key == "androidDisplayXDpi" || key == "androidDisplayYDpi") lua_number(dpi);
    else if (key == "androidDisplayWidthInInches") lua_number(egl.width / dpi);
    else if (key == "androidDisplayHeightInInches") lua_number(egl.height / dpi);
    else lua("lua_pushnil");
    return 1;
}

void CoronaGame::install_java() {
    UnityGame::install_java();
    install_audio_track();
    JavaWorld &j = *java_;
    for (const char *c : {"android/graphics/Point", "android/graphics/Bitmap", "android/os/SystemClock", "android/util/Base64", "java/security/KeyFactory", "java/security/Signature",
                          "java/security/spec/X509EncodedKeySpec", "java/lang/Number", "java/io/InputStream", "java/io/OutputStream", "java/lang/NullPointerException", "java/io/IOException",
                          "java/lang/IllegalArgumentException", "java/lang/IllegalStateException", "java/lang/RuntimeException", "java/lang/Enum"})
        j.known_classes.insert(c);
    auto num = [](uint64_t v) { return [v](JCall &) -> uint64_t { return v; }; };
    auto text = [](const std::string &s) { return [s](JCall &c) -> uint64_t { return c.string(s); }; };
    auto fnum = [num](float f) { return num(fbits(f)); };
    const std::string B = "NativeToJavaBridge.";

    // the runtime's life
    j.on(B + "callOnRuntimeLoaded", [this](JCall &c) -> uint64_t {
        lua_ = static_cast<gaddr>(c.n[0]);
        lua_run("package.cpath = '" + dir_ + "/lib/lib?.so;' .. package.cpath", "start", 0);
        return 0;
    });
    j.on(B + "callOnRuntimeExiting", [this](JCall &) -> uint64_t { quit_ = true; return 0; });
    j.on(B + "callOnRuntimeStarted", [this](JCall &) -> uint64_t { rt.log("the game's main.lua has run"); return 0; });
    j.on(B + "callDisplayUpdate", [this](JCall &) -> uint64_t { swap_ = true; return 0; });
    j.on(B + "callSetTimer", [this](JCall &c) -> uint64_t {
        int ms = c.i(0);
        interval_us_ = ms <= 0 ? 33333 : ms <= 17 ? 16667 : ms <= 34 ? 33333 : ms * 1000ll;  // it means 60 and 30 a second
        rt.log("frames every %d ms", ms);
        return 0;
    });
    j.on(B + "callRequestSystem", [this](JCall &c) -> uint64_t {
        std::string what;
        for (auto &o : c.o) if (o && !o->text.empty()) what = o->text;
        rt.log("the game asks the system: %s", what.c_str());
        if (what == "exitApplication") { quit_ = true; return 1; }
        return 0;
    });

    // modules written in Java
    j.on(B + "callLoadClass", [this](JCall &c) -> uint64_t {
        std::string pkg = c.str(2), cls = c.str(3), full = pkg + "/" + cls;
        std::replace(full.begin(), full.end(), '.', '/');
        const char *code = full == "plugin/gamestick/LuaLoader" ? kGameStick : full == "network/LuaLoader" ? kNetwork : nullptr;
        if (code) return lua_run(code, pkg.c_str(), 1, rt.thunks.function("pk_achievement", true));
        rt.log("module %s: %s", full.c_str(), java_->known_classes.count(full) ? "written in Java, not here" : "the game doesn't have it");
        return 0;
    });
    j.on(B + "callLoadFile", num(0));
    j.on(B + "callPushSystemInfoToLua", [this](JCall &c) -> uint64_t { return static_cast<uint64_t>(system_info(c.str(2))); });
    j.on(B + "callPushLocationNameCoordinatesToLua", [this](JCall &) -> uint64_t { lua_number(0); lua_number(0); return 2; });

    // files
    j.on(B + "callGetAssetFileLocation", [this](JCall &c) -> uint64_t {
        std::string n = "assets/" + c.str(0);
        if (!apk_->has(n)) return 0;
        uint32_t off = 0, size = 0;
        bool plain = apk_->stored(n, off, size);
        java_->call_native(main_->cpu(), kShim, "nativeSetZipFileEntryInfo", nullptr, {static_cast<uint32_t>(c.n[1]), static_cast<uint32_t>(c.n[1] >> 32), str(apk_path_), str(n), off, 0, size, 0, !plain});
        return 1;
    });
    j.on(B + "callGetBytesFromFile", [this](JCall &c) -> uint64_t {
        std::vector<uint8_t> d = file(c.str(0));
        if (d.empty()) return 0;
        c.ret = java_->bytes(static_cast<uint32_t>(d.size()));
        std::memcpy(rt.mem.host(c.ret->data), d.data(), d.size());
        return 0;
    });
    j.on(B + "callGetRawAssetExists", [this](JCall &c) -> uint64_t { return apk_->has("assets/" + c.str(1)); });
    j.on(B + "callGetCoronaResourceFileExists", [this](JCall &c) -> uint64_t { return ::access((dir_ + "/files/coronaResources/" + c.str(1)).c_str(), F_OK) == 0; });
    j.on(B + "callExternalizeResource", [this](JCall &c) -> uint64_t {
        std::string p = on_disk(c.str(0));
        return p.empty() ? 0 : c.string(p);
    });

    // pictures and text
    j.on(B + "callLoadBitmap", [this](JCall &c) -> uint64_t { return load_bitmap(c); });
    j.on(B + "callRenderText", [this](JCall &c) -> uint64_t {
        UnityPlatform::Picture p;
        std::string font = c.str(3), file_name;
        for (const char *ext : {".ttf", ".otf", ""}) if (!font.empty() && file_name.empty() && apk_->has("assets/" + font + ext)) file_name = on_disk(font + ext);
        if (c.str(2).empty() || c.f(4) <= 0 || !platform.draw_text ||
            !platform.draw_text({c.str(2), font, file_name, c.f(4), c.i(5) != 0, c.i(6), c.i(7), c.i(8), c.str(9)}, p)) return 0;
        return copy_bitmap(c.n[1], p, true, 1);
    });
    j.on(B + "callGetFonts", [this](JCall &c) -> uint64_t {
        c.ret = std::make_shared<JObject>();
        c.ret->kind = JObject::ObjectArray;
        c.ret->cls = "[Ljava/lang/String;";
        for (const char *f : {"Roboto-Regular", "Roboto-Bold", "DroidSans", "DroidSans-Bold"}) c.ret->items.push_back(java_->string(f));
        c.ret->length = static_cast<uint32_t>(c.ret->items.size());
        return 0;
    });
    j.on(B + "callGetDefaultFontSize", fnum(14.0f * static_cast<float>(platform.dpi) / 160.0f));
    j.on(B + "callSaveBitmap", num(0));

    // the phone
    j.on(B + "callGetModel", text(platform.model));
    j.on(B + "callGetName", text("unknown"));
    j.on(B + "callGetProductName", text(platform.model));
    j.on(B + "callGetManufacturerName", text(platform.manufacturer));
    j.on(B + "callGetPlatformVersion", text("4.4.2"));
    j.on(B + "callGetTargetedStoreName", [this](JCall &c) -> uint64_t { return c.string(meta_.count("targetedAppStore") ? meta_["targetedAppStore"] : "none"); });
    j.on(B + "callGetUniqueIdentifier", text(platform.android_id));
    j.on(B + "callGetPreference", [this](JCall &c) -> uint64_t {
        switch (c.i(0)) {
        case 1: return c.string(platform.language);
        case 2: return c.string(platform.country);
        case 3: return c.string(platform.language == "en" ? "English" : platform.language);
        default: return c.string(platform.language + "_" + platform.country);
        }
    });
    j.on(B + "callGetIdleTimer", num(1));
    j.on(B + "callGetStatusBarHeight", num(0));
    j.on(B + "callGetStatusBarMode", num(0));
    j.on(B + "callHasAccelerometer", num(0));
    j.on(B + "callHasGyroscope", num(0));
    j.on(B + "callHasMediaSource", num(0));
    j.on(B + "callCanShowPopup", num(0));
    j.on(B + "callVibrate", [this](JCall &) -> uint64_t { if (platform.vibrate) platform.vibrate(100); return 0; });
    j.on(B + "callOpenUrl", [this](JCall &c) -> uint64_t {
        std::string u = c.str(1);
        if (u.empty() || !platform.open_url) return 0;
        platform.open_url(u.find("://") == std::string::npos ? "http://" + u : u);
        return 1;
    });
    j.on(B + "callShowNativeAlert", [this](JCall &c) -> uint64_t {
        std::vector<std::string> buttons;
        if (c.o.size() > 3 && c.o[3]) for (auto &b : c.o[3]->items) buttons.push_back(b ? b->text : "");
        rt.log("message: %s: %s", c.str(1).c_str(), c.str(2).c_str());
        if (platform.show_alert) platform.show_alert(c.str(1), c.str(2), buttons);
        else alert_result(-1);
        return 0;
    });

    // checksums (crypto.*)
    auto digest = [this](JCall &c, const std::string &key, const JRef &data) -> uint64_t {
        if (!platform.digest || !data) return 0;
        const uint8_t *p = rt.mem.host(data->data);
        std::vector<uint8_t> d = platform.digest(c.str(0), key, std::vector<uint8_t>(p, p + data->length));
        if (d.empty()) return 0;
        c.ret = java_->bytes(static_cast<uint32_t>(d.size()));
        std::memcpy(rt.mem.host(c.ret->data), d.data(), d.size());
        return 0;
    };
    j.on(B + "callCryptoCalculateDigest", [digest](JCall &c) { return digest(c, "", c.o[1]); });
    j.on(B + "callCryptoCalculateHMAC", [digest](JCall &c) { return digest(c, c.str(1), c.o[2]); });
    j.on(B + "callCryptoGetDigestLength", [](JCall &c) -> uint64_t {
        static const std::map<std::string, uint32_t> k = {{"MD4", 16}, {"MD5", 16}, {"SHA-1", 20}, {"SHA-224", 28}, {"SHA-256", 32}, {"SHA-384", 48}, {"SHA-512", 64}};
        auto it = k.find(c.str(0));
        return it == k.end() ? 0 : it->second;
    });

    // controllers and touches
    j.on(B + "callSetEventNotification", [this](JCall &c) -> uint64_t { if (c.i(1) == 5) multitouch_ = c.i(2) != 0; return 0; });
    auto all = [this](JCall &) -> uint64_t { for (auto &d : device_no_) describe(d.first); return 0; };
    j.on(B + "callFetchAllInputDevices", all);
    j.on(B + "callFetchInputDevice", all);

    // sounds and videos by Android's own players (media.*)
    auto load = [this](JCall &c) -> uint64_t {
        std::string p = on_disk(c.str(2));
        if (!p.empty()) { if (!sounds_.count(p)) sounds_[p] = media("sound_load", 0, p); sound_of_[c.i(1)] = sounds_[p]; }
        return 0;
    };
    j.on(B + "callLoadSound", load);
    j.on(B + "callLoadEventSound", load);
    j.on(B + "callPlaySound", [this](JCall &c) -> uint64_t {
        std::string p = on_disk(c.str(2));
        if (sound_of_.count(c.i(1))) media("sound_play", sound_of_[c.i(1)]);
        else if (!p.empty()) media("music_play", 0, p, 1, c.i(3));
        return 0;
    });
    j.on(B + "callStopSound", [this](JCall &) -> uint64_t { media("music_stop", 0); return 0; });
    j.on(B + "callPauseSound", [this](JCall &) -> uint64_t { media("music_pause", 0); return 0; });
    j.on(B + "callResumeSound", [this](JCall &) -> uint64_t { media("music_resume", 0); return 0; });
    j.on(B + "callGetVolume", fnum(1));
    j.on(B + "callPlayVideo", [this](JCall &c) -> uint64_t {
        video_listener_ = c.i(1);
        std::string u = c.str(2);
        bool url = u.find("://") != std::string::npos;
        if (!url) u = on_disk(u);
        if (!platform.play_video || u.empty()) { video_finished(); return 0; }
        video_ = true;
        platform.play_video({u, url, 0, 0, 0, 1, 1});
        return 0;
    });

    // the shops are gone
    j.on(B + "callGetAvailableStoreNames", [](JCall &) -> uint64_t { return 0; });
    for (const char *n : {"callOnAudioEnabled", "callOnRuntimeWillLoadMain", "callOnRuntimeResumed", "callOnRuntimeSuspended", "callCancelTimer", "callPushLaunchArgumentsToLuaTable",
                          "callPushApplicationOpenArgumentsToLuaTable", "callSetIdleTimer", "callSetStatusBarMode", "callSetVolume", "callSetAccelerometerInterval",
                          "callSetGyroscopeInterval", "callSetLocationAccuracy", "callSetLocationThreshold", "callCancelNativeAlert", "callShowNativeActivityIndicator",
                          "callCloseNativeActivityIndicator", "callFlurryInit", "callFlurryEvent", "callNotificationCancel", "callNotificationCancelAll", "callNotificationSchedule",
                          "callStoreInit", "callStorePurchase", "callStoreFinishTransaction", "callStoreRestoreCompletedTransactions", "callShowSplashScreen", "callInvokeLuaErrorHandler",
                          "callVibrateInputDevice", "callGooglePushNotificationsRegister", "callGooglePushNotificationsUnregister", "callShowAppStorePopup", "callFBPublishInstall", "callHttpPost"})
        j.on(B + n, num(0));
    j.on("SystemClock.uptimeMillis", [](JCall &) -> uint64_t { return static_cast<uint64_t>(now_us() / 1000); });
    j.on("SystemClock.elapsedRealtime", [](JCall &) -> uint64_t { return static_cast<uint64_t>(now_us() / 1000); });

    // for the GameStick module: a lua_CFunction that reports an achievement
    rt.def("pk_achievement", [this](Cpu &c) {
        gaddr s = static_cast<gaddr>(c.call(rt.symbol("lua_tolstring"), {c.arg(0), 1, 0}));
        if (s) achievement(rt.read_string(s), 100, true);
        c.ret(0);
    });
    // Android's C functions for a Bitmap's pixels
    rt.def("AndroidBitmap_getInfo", [this](Cpu &c) {
        JRef b = java_->get(c.arg(1));
        if (!b || !b->data) { c.ret(static_cast<uint32_t>(-1)); return; }
        uint32_t v[5] = {static_cast<uint32_t>(b->num["width"]), static_cast<uint32_t>(b->num["height"]), static_cast<uint32_t>(b->num["stride"]), static_cast<uint32_t>(b->num["format"]), 0};
        std::memcpy(rt.mem.host(c.arg(2)), v, sizeof v);
        c.ret(0);
    });
    rt.def("AndroidBitmap_lockPixels", [this](Cpu &c) {
        JRef b = java_->get(c.arg(1));
        if (!b || !b->data) { c.ret(static_cast<uint32_t>(-1)); return; }
        if (c.arg(2)) std::memcpy(rt.mem.host(c.arg(2)), &b->data, 4);
        c.ret(0);
    });
    rt.def("AndroidBitmap_unlockPixels", [](Cpu &c) { c.ret(0); });
}

}  // namespace po
