#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime: files (SceIofilemgr / the sceIo functions in SceLibKernel) and the
 * FIOS2 file library, including its PSARC archives (the game's Archive.psarc files are mounted through
 * sceFiosArchiveMountSync and read as if their files were on disk). */
#include "vrt.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <ctype.h>
#include <time.h>

/* ------------------------------------------------------------------ paths */
/* app0:x, /app0/x -> the game folder; ux0:/savedata0:/cache0: -> under the save folder; addcont0: (the game's
 * downloadable content, one folder per item such as 00DLC00200000000) -> the save folder's addcont, where the app's
 * Add DLC puts it */
const char *host_path(const char *g, char *buf, size_t n) {
    if (!g) { snprintf(buf, n, "%s", vrt_game_path); return buf; }
    const char *rest = NULL, *root = vrt_game_path;
    char sub[64] = "";
    if (!strncmp(g, "app0:", 5)) rest = g + 5;
    else if (!strncmp(g, "/app0/", 6) || !strcmp(g, "/app0")) rest = g + 5;
    else if (!strncmp(g, "savedata0:", 10)) { rest = g + 10; root = vrt_save_path; snprintf(sub, sizeof sub, "/savedata"); }
    else if (!strncmp(g, "/savedata0/", 11)) { rest = g + 10; root = vrt_save_path; snprintf(sub, sizeof sub, "/savedata"); }
    else if (!strncmp(g, "cache0:", 7)) { rest = g + 7; root = vrt_save_path; snprintf(sub, sizeof sub, "/cache"); }
    else if (!strncmp(g, "addcont0:", 9)) { rest = g + 9; root = vrt_save_path; snprintf(sub, sizeof sub, "/addcont"); }
    else if (!strncmp(g, "/addcont0/", 10) || !strcmp(g, "/addcont0")) { rest = g + 9; root = vrt_save_path; snprintf(sub, sizeof sub, "/addcont"); }
    else if (!strncmp(g, "ux0:", 4)) { rest = g + 4; root = vrt_save_path; snprintf(sub, sizeof sub, "/ux0"); }
    else if (!strncmp(g, "photo0:", 7)) { rest = g + 7; root = vrt_save_path; snprintf(sub, sizeof sub, "/photo"); }
    else if (g[0] != '/' && !strchr(g, ':')) rest = g;           /* relative: the game folder */
    else rest = g;
    while (*rest == '/') rest++;
    snprintf(buf, n, "%s%s/%s", root, sub, rest);
    if (sub[0]) {   /* make the folders */
        char d[1100]; snprintf(d, sizeof d, "%s%s", root, sub); mkdir(d, 0755);
    }
    return buf;
}

/* a path's case may differ from the files (the Vita's file system ignores case): find the real name */
static const char *fix_case(const char *path, char *out, size_t n) {
    struct stat st;
    if (!stat(path, &st)) return path;
    snprintf(out, n, "%s", path);
    char *p = out + 1;
    while (p && *p) {
        char *slash = strchr(p, '/');
        if (slash) *slash = 0;
        char parent[1100]; snprintf(parent, sizeof parent, "%.*s", (int)(p - out - 1), out);
        if (!parent[0]) snprintf(parent, sizeof parent, "/");
        if (stat(out, &st)) {
            DIR *d = opendir(parent);
            if (d) {
                struct dirent *e;
                while ((e = readdir(d))) if (!strcasecmp(e->d_name, p)) { memcpy(p, e->d_name, strlen(p)); break; }
                closedir(d);
            }
        }
        if (slash) { *slash = '/'; p = slash + 1; } else p = NULL;
    }
    return out;
}

/* ------------------------------------------------------------------ PSARC archives */
typedef struct { char *name; uint64_t size, offset; uint32_t block; } PsarcFile;
typedef struct {
    char mount[256];           /* the mount point, as the game writes it (no trailing slash) */
    int fd;
    uint32_t block_size;
    uint32_t *blocks; uint32_t nblocks;   /* compressed size of each block (0 = a full block) */
    uint64_t *block_off;
    PsarcFile *files; uint32_t nfiles;
    int ignore_case;
} Psarc;
static Psarc *archives[16];
static pthread_mutex_t archive_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be40(const uint8_t *p) { return (uint64_t)p[0] << 32 | (uint64_t)be32(p + 1); }

/* reads [off, off+len) of an archived file's data into dst; returns the bytes read */
static uint64_t psarc_read(Psarc *a, PsarcFile *f, uint64_t off, uint8_t *dst, uint64_t len) {
    if (off >= f->size) return 0;
    if (len > f->size - off) len = f->size - off;
    uint64_t done = 0;
    uint8_t *cbuf = malloc(a->block_size), *ubuf = malloc(a->block_size);
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t bi = f->block + (uint32_t)(pos / a->block_size), in = (uint32_t)(pos % a->block_size);
        if (bi >= a->nblocks) break;
        uint32_t csize = a->blocks[bi] ? a->blocks[bi] : a->block_size;
        uint64_t remaining_file = f->size - (pos - in);   /* bytes of the file from this block's start */
        uint32_t usize = remaining_file < a->block_size ? (uint32_t)remaining_file : a->block_size;
        if (pread(a->fd, cbuf, csize, (off_t)a->block_off[bi]) != (ssize_t)csize) break;
        const uint8_t *src = cbuf;
        if (csize < usize || (cbuf[0] == 0x78 && (cbuf[1] == 0xda || cbuf[1] == 0x9c || cbuf[1] == 0x01 || cbuf[1] == 0x5e) && csize != usize)) {
            uLongf out = a->block_size;
            if (uncompress(ubuf, &out, cbuf, csize) == Z_OK) src = ubuf;
        }
        uint32_t take = usize - in;
        if (take > len - done) take = (uint32_t)(len - done);
        memcpy(dst + done, src + in, take);
        done += take;
    }
    free(cbuf); free(ubuf);
    return done;
}

static Psarc *psarc_open(const char *host, const char *mount) {
    int fd = open(host, O_RDONLY);
    if (fd < 0) return NULL;
    uint8_t h[32];
    if (pread(fd, h, 32, 0) != 32 || memcmp(h, "PSAR", 4)) { close(fd); return NULL; }
    uint32_t toc_len = be32(h + 12), esize = be32(h + 16), n = be32(h + 20), bsize = be32(h + 24), flags = be32(h + 28);
    if (memcmp(h + 8, "zlib", 4)) rt_log("[psarc] %s: compression %.4s (only zlib is read)", host, (char *)h + 8);
    uint8_t *toc = malloc(toc_len);
    if (pread(fd, toc, toc_len, 0) != (ssize_t)toc_len) { free(toc); close(fd); return NULL; }
    Psarc *a = calloc(1, sizeof *a);
    a->fd = fd; a->block_size = bsize; a->ignore_case = flags & 1;
    snprintf(a->mount, sizeof a->mount, "%s", mount);
    size_t ml = strlen(a->mount);
    while (ml && a->mount[ml - 1] == '/') a->mount[--ml] = 0;
    a->nfiles = n;
    a->files = calloc(n, sizeof *a->files);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = toc + 32 + (size_t)esize * i;
        a->files[i].block = be32(e + 16); a->files[i].size = be40(e + 20); a->files[i].offset = be40(e + 25);
    }
    /* block sizes: 2 bytes each for 64 KB blocks, 3 for up to 16 MB, else 4 */
    int bw = bsize <= 0x10000 ? 2 : bsize <= 0x1000000 ? 3 : 4;
    size_t start = 32 + (size_t)esize * n;
    a->nblocks = (uint32_t)((toc_len - start) / bw);
    a->blocks = calloc(a->nblocks + 1, 4);
    a->block_off = calloc(a->nblocks + 1, 8);
    for (uint32_t i = 0; i < a->nblocks; i++) {
        const uint8_t *p = toc + start + (size_t)bw * i;
        a->blocks[i] = bw == 2 ? (uint32_t)(p[0] << 8 | p[1]) : bw == 3 ? (uint32_t)(p[0] << 16 | p[1] << 8 | p[2]) : be32(p);
    }
    free(toc);
    /* each file's blocks are contiguous from its offset */
    for (uint32_t i = 0; i < n; i++) {
        uint64_t off = a->files[i].offset;
        uint32_t nb = (uint32_t)((a->files[i].size + bsize - 1) / bsize);
        for (uint32_t k = 0; k < nb && a->files[i].block + k < a->nblocks; k++) {
            uint32_t bi = a->files[i].block + k;
            a->block_off[bi] = off;
            off += a->blocks[bi] ? a->blocks[bi] : bsize;
        }
    }
    /* entry 0 is the manifest: the names of the others, one per line */
    if (n) {
        uint8_t *man = malloc(a->files[0].size + 1);
        uint64_t got = psarc_read(a, &a->files[0], 0, man, a->files[0].size);
        man[got] = 0;
        char *p = (char *)man;
        for (uint32_t i = 1; i < n && p; i++) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = 0;
            size_t l = strlen(p);
            if (l && p[l - 1] == '\r') p[--l] = 0;
            a->files[i].name = strdup(p[0] == '/' ? p + 1 : p);
            p = nl ? nl + 1 : NULL;
        }
        free(man);
    }
    rt_log("[psarc] mounted %s at %s: %u files", host, a->mount, n ? n - 1 : 0);
    return a;
}

/* every file in an archive (not mounted: for the shader warm-up's search), up to max_size bytes each */
void vrt_psarc_each(const char *host, uint64_t max_size, void (*fn)(const uint8_t *data, uint64_t size, void *u), void *u) {
    Psarc *a = psarc_open(host, "");
    if (!a) return;
    for (uint32_t i = 1; i < a->nfiles; i++) {
        if (!a->files[i].size || a->files[i].size > max_size) continue;
        uint8_t *d = malloc(a->files[i].size);
        if (!d) continue;
        uint64_t got = psarc_read(a, &a->files[i], 0, d, a->files[i].size);
        fn(d, got, u);
        free(d);
    }
    for (uint32_t i = 0; i < a->nfiles; i++) free(a->files[i].name);
    free(a->files); free(a->blocks); free(a->block_off);
    close(a->fd);
    free(a);
}

/* finds a file in a mounted archive by the game's path */
static PsarcFile *psarc_find(const char *gpath, Psarc **out) {
    pthread_mutex_lock(&archive_lock);
    for (int k = 0; k < 16; k++) {
        Psarc *a = archives[k];
        if (!a) continue;
        size_t ml = strlen(a->mount);
        if (strncasecmp(gpath, a->mount, ml) || (gpath[ml] != '/' && gpath[ml])) continue;
        const char *rel = gpath + ml;
        while (*rel == '/') rel++;
        for (uint32_t i = 1; i < a->nfiles; i++)
            if (a->files[i].name && !strcasecmp(a->files[i].name, rel)) { *out = a; pthread_mutex_unlock(&archive_lock); return &a->files[i]; }
    }
    pthread_mutex_unlock(&archive_lock);
    return NULL;
}

/* ------------------------------------------------------------------ open files: a host fd, or an archived file */
typedef struct { int used, fd; Psarc *arc; PsarcFile *af; uint64_t pos; char path[256]; } VFile;
static VFile files[1024];
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;

static int file_new(void) {
    pthread_mutex_lock(&files_lock);
    for (int i = 3; i < 1024; i++) if (!files[i].used) { memset(&files[i], 0, sizeof files[i]); files[i].used = 1; files[i].fd = -1; pthread_mutex_unlock(&files_lock); return i; }
    pthread_mutex_unlock(&files_lock);
    return -1;
}
static VFile *file_get(uint32_t h) { return h < 1024 && files[h].used ? &files[h] : NULL; }

/* opens a file the game names; flags in the Vita's SCE_O_* values. Returns a handle or a negative error */
/* English text. DOAX3 (Asia) has its text in four languages (00/message/chn, jpn, kor, usa), and a new save picks
   Japanese whatever the system language. The game finds its files through 00/package_data.bin (a table of 36-byte
   entries: name hash, type, name offset, location, size; the names after them), and reads each at the size given
   there, so the English text comes in there: the game gets a copy of the table in which every Japanese message
   file's entry describes the English one (its name, size and place; the hash stays, so lookups still find it).
   Screen layouts with their own text (X_KSLT.kslt: options, character profiles, guides, status) get the same
   swap for their X_ENG_KSLT.kslt. The copy is kept beside the save folder. VITA_TEXT_LANG=jpn keeps the Japanese. */
static const char *english_index(const char *host, char *out, size_t n) {
    const char *e = getenv("VITA_TEXT_LANG");
    size_t hl = strlen(host);
    if ((e && !strcmp(e, "jpn")) || hl < 16 || strcmp(host + hl - 16, "package_data.bin")) return host;
    FILE *f = fopen(host, "rb");
    if (!f) return host;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = sz > 0x90 && sz < (64 << 20) ? malloc(sz) : NULL;
    if (!d || fread(d, 1, sz, f) != (size_t)sz) { fclose(f); free(d); return host; }
    fclose(f);
    uint32_t count; memcpy(&count, d + 0x68, 4);
    if (memcmp(d, "pkginfo", 7) || memcmp(d + 0x60, "btif", 4) || 0x90 + (uint64_t)count * 36 >= (uint64_t)sz) { free(d); return host; }
    const size_t names = 0x90 + (size_t)count * 36;
    #define ENT(i) (d + 0x90 + (size_t)(i) * 36)
    #define NAME(i) ((const char *)d + names + ({ uint32_t o_; memcpy(&o_, ENT(i) + 8, 4); o_; }))
    int changed = 0;
    for (uint32_t i = 0; i < count; i++) {
        const char *nm = NAME(i);
        if ((size_t)(nm - (const char *)d) >= (size_t)sz) continue;
        char want[512];
        const char *m = strstr(nm, "/message/jpn/"), *suf = m ? strstr(m, "_JPN.") : NULL;
        const char *kslt = strstr(nm, "_KSLT.kslt");
        if (suf)        /* message text: 00/message/jpn/X_JPN.bin -> 00/message/usa/X_USA.bin */
            snprintf(want, sizeof want, "%.*s/message/usa/%.*s_USA%s", (int)(m - nm), nm, (int)(suf - (m + 13)), m + 13, suf + 4);
        else if (kslt && !strstr(nm, "_ENG_KSLT"))   /* screens with text in them: X_KSLT.kslt -> X_ENG_KSLT.kslt */
            snprintf(want, sizeof want, "%.*s_ENG%s", (int)(kslt - nm), nm, kslt);
        else continue;
        for (uint32_t j = 0; j < count; j++) {
            if (strcmp(NAME(j), want)) continue;
            memcpy(ENT(i) + 4, ENT(j) + 4, 32);   /* all but the hash */
            changed++;
            break;
        }
    }
    #undef NAME
    #undef ENT
    if (!changed) { free(d); return host; }
    char dir[1100]; snprintf(dir, sizeof dir, "%s", vrt_save_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) snprintf(slash, sizeof dir - (slash - dir), "/patched");
    else snprintf(dir, sizeof dir, "patched");   /* (a save folder given as a bare name) */
    mkdir(dir, 0755);
    unsigned h = 5381; for (const char *q = host; *q; q++) h = h * 33 + (unsigned char)*q;
    snprintf(out, n, "%s/package_data_english_%08x.bin", dir, h);
    FILE *w = fopen(out, "wb");
    int ok = w && fwrite(d, 1, sz, w) == (size_t)sz;
    if (w && fclose(w)) ok = 0;
    free(d);
    if (!ok) return host;
    static int said;
    if (!said++) rt_log("[io] English text: %d files (messages and screens) in %s", changed, host);
    return out;
}

/* texture mods (the game page's Texture Mods, app VitaTextures.kt): a file in <game folder>/kiln_mods/files/ at a
   file's path in the game ("01/character/..."; the same for a loose file and one in an archive) is read in its
   place. They're the originals' sizes (the game reads at the sizes in its index). -1 if there's none. */
static int mod_open(const char *rel) {
    static int have = -1;
    char p[1400];
    if (have < 0) { struct stat st; snprintf(p, sizeof p, "%s/kiln_mods/files", vrt_game_path); have = stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
    if (!have || !rel || !*rel) return -1;
    while (*rel == '/') rel++;
    snprintf(p, sizeof p, "%s/kiln_mods/files/%s", vrt_game_path, rel);
    char fx[1400];
    int fd = open(fix_case(p, fx, sizeof fx), O_RDONLY);
    if (fd >= 0) rt_log("[io] mod: %s", rel);
    return fd;
}

static int vopen(const char *gpath, uint32_t flags) {
    if (!gpath) return (int)0x80010002;
    Psarc *a; PsarcFile *af = psarc_find(gpath, &a);
    if (af && getenv("VITA_IO_LOG")) rt_log("[io] open %s (archived %s)", gpath, af->name);
    if (af && (flags & 3) == 1) {   // (read only) a mod in its place?
        int mfd = mod_open(af->name);
        if (mfd >= 0) {
            int h = file_new();
            if (h < 0) { close(mfd); return (int)0x80010018; }
            files[h].fd = mfd;
            snprintf(files[h].path, sizeof files[h].path, "%s", gpath);
            return h;
        }
    }
    if (af) {
        int h = file_new();
        if (h < 0) return (int)0x80010018;
        files[h].arc = a; files[h].af = af;
        snprintf(files[h].path, sizeof files[h].path, "%s", gpath);
        return h;
    }
    char hp[1100], fx[1100];
    host_path(gpath, hp, sizeof hp);
    const char *p = fix_case(hp, fx, sizeof fx);
    char eng[1100];
    p = english_index(p, eng, sizeof eng);
    int of = 0;
    switch (flags & 3) { case 1: of = O_RDONLY; break; case 2: of = O_WRONLY; break; default: of = O_RDWR; }
    if (flags & 0x100) of |= O_APPEND;
    if (flags & 0x200) of |= O_CREAT;
    if (flags & 0x400) of |= O_TRUNC;
    if (flags & 0x800) of |= O_EXCL;
    int fd = -1;
    size_t gl = strlen(vrt_game_path);
    if ((flags & 3) == 1 && !strncmp(p, vrt_game_path, gl) && p[gl] == '/') fd = mod_open(p + gl + 1);   // a mod in its place?
    if (fd < 0) fd = open(p, of, 0644);
    if (fd >= 0 && getenv("VITA_IO_LOG")) rt_log("[io] open %s (loose %s)", gpath, p);
    if (fd < 0) {
        if (vrt_trace) rt_log("[io] open %s (%s): %s", gpath, p, strerror(errno));
        return (int)0x80010002;   /* SCE_ERROR_ERRNO_ENOENT */
    }
    int h = file_new();
    if (h < 0) { close(fd); return (int)0x80010018; }
    files[h].fd = fd;
    snprintf(files[h].path, sizeof files[h].path, "%s", gpath);
    if (vrt_trace) rt_log("[io] open %s -> %d", gpath, h);
    return h;
}
static int64_t vread(VFile *f, uint32_t dst, uint64_t n) {
    if (f->af) {
        uint64_t got = psarc_read(f->arc, f->af, f->pos, M + dst, n);
        f->pos += got;
        return (int64_t)got;
    }
    ssize_t r = read(f->fd, M + dst, n);
    return r < 0 ? (int64_t)0x80010005 : r;
}
static int64_t vpread(VFile *f, uint32_t dst, uint64_t n, uint64_t off) {
    if (f->af) return (int64_t)psarc_read(f->arc, f->af, off, M + dst, n);
    ssize_t r = pread(f->fd, M + dst, n, (off_t)off);
    return r < 0 ? (int64_t)0x80010005 : r;
}
static int64_t vseek(VFile *f, int64_t off, int whence) {
    if (f->af) {
        int64_t base = whence == 1 ? (int64_t)f->pos : whence == 2 ? (int64_t)f->af->size : 0;
        if (base + off < 0) return (int64_t)0x80010016;
        f->pos = (uint64_t)(base + off);
        return (int64_t)f->pos;
    }
    off_t r = lseek(f->fd, off, whence);
    return r < 0 ? (int64_t)0x80010016 : r;
}
static uint64_t vsize(VFile *f) {
    if (f->af) return f->af->size;
    struct stat st; fstat(f->fd, &st); return (uint64_t)st.st_size;
}
static void vclose(VFile *f) { if (f->fd >= 0) close(f->fd); f->used = 0; }

/* ------------------------------------------------------------------ sceIo */
HLE(sceIoOpen) { RET(c, (uint32_t)vopen(STR(ARG(c, 0)), ARG(c, 1))); }
HLE(sceIoClose) { VFile *f = file_get(ARG(c, 0)); if (!f) { RET(c, 0x80010009); return; } vclose(f); RET(c, 0); }
HLE(sceIoRead) { VFile *f = file_get(ARG(c, 0)); if (!f) { RET(c, 0x80010009); return; } RET(c, (uint32_t)vread(f, ARG(c, 1), ARG(c, 2))); }
HLE(sceIoWrite) {
    uint32_t h = ARG(c, 0);
    if (h == 1 || h == 2) { rt_log("[game] %.*s", (int)ARG(c, 2), STR(ARG(c, 1))); RET(c, ARG(c, 2)); return; }
    VFile *f = file_get(h);
    if (!f || f->af) { RET(c, 0x80010009); return; }
    ssize_t r = write(f->fd, M + ARG(c, 1), ARG(c, 2));
    RET(c, r < 0 ? 0x80010005 : (uint32_t)r);
}
/* sceIoLseek(fd, offset (r2:r3), whence) */
HLE(sceIoLseek) { VFile *f = file_get(ARG(c, 0)); if (!f) { RET64(c, 0xffffffff80010009ull); return; } RET64(c, (uint64_t)vseek(f, (int64_t)ARG64(c, 2), (int)ARG(c, 4))); }
HLE(sceIoLseek32) { VFile *f = file_get(ARG(c, 0)); if (!f) { RET(c, 0x80010009); return; } RET(c, (uint32_t)vseek(f, (int32_t)ARG(c, 1), (int)ARG(c, 2))); }
/* sceIoPread(fd, buf, size, offset): the 64-bit offset goes on the stack */
HLE(sceIoPread) { VFile *f = file_get(ARG(c, 0)); if (!f) { RET(c, 0x80010009); return; } RET(c, (uint32_t)vpread(f, ARG(c, 1), ARG(c, 2), ARG64(c, 4))); }
HLE(sceIoPwrite) {
    VFile *f = file_get(ARG(c, 0));
    if (!f || f->af) { RET(c, 0x80010009); return; }
    ssize_t r = pwrite(f->fd, M + ARG(c, 1), ARG(c, 2), (off_t)ARG64(c, 4));
    RET(c, r < 0 ? 0x80010005 : (uint32_t)r);
}
HLE(sceIoSync) { RET(c, 0); }
HLE(sceIoSyncByFd) { RET(c, 0); }

static void put_datetime(uint32_t p, time_t t) {
    struct tm tm; gmtime_r(&t, &tm);
    ST16(p, (uint16_t)(tm.tm_year + 1900)); ST16(p + 2, (uint16_t)(tm.tm_mon + 1)); ST16(p + 4, (uint16_t)tm.tm_mday);
    ST16(p + 6, (uint16_t)tm.tm_hour); ST16(p + 8, (uint16_t)tm.tm_min); ST16(p + 10, (uint16_t)tm.tm_sec); ST32(p + 12, 0);
}
/* SceIoStat: mode, attr, size (8), ctime, atime, mtime (16 each), private[6] */
static void put_stat(uint32_t p, int dir, uint64_t size, time_t mt) {
    memset(M + p, 0, 88);
    ST32(p, dir ? 0x1000 | 0x1ff : 0x2000 | 0x1b6);
    ST32(p + 4, dir ? 0x10 : 0x20);
    ST32(p + 8, (uint32_t)size); ST32(p + 12, (uint32_t)(size >> 32));
    put_datetime(p + 16, mt); put_datetime(p + 32, mt); put_datetime(p + 48, mt);
}
static uint32_t vstat(const char *g, uint32_t out) {
    Psarc *a; PsarcFile *af = psarc_find(g, &a);
    if (af) { put_stat(out, 0, af->size, 0); return 0; }
    char hp[1100], fx[1100]; host_path(g, hp, sizeof hp);
    struct stat st;
    if (stat(fix_case(hp, fx, sizeof fx), &st)) return 0x80010002;
    put_stat(out, S_ISDIR(st.st_mode), (uint64_t)st.st_size, st.st_mtime);
    return 0;
}
HLE(sceIoGetstat) {
    int r = vstat(STR(ARG(c, 0)), ARG(c, 1));
    if (getenv("VITA_IO_LOG")) rt_log("[io] stat %s -> %08x", STR(ARG(c, 0)), r);
    RET(c, r);
}
HLE(sceIoGetstatByFd) {
    VFile *f = file_get(ARG(c, 0));
    if (!f) { RET(c, 0x80010009); return; }
    put_stat(ARG(c, 1), 0, vsize(f), 0);
    RET(c, 0);
}
HLE(sceIoChstat) { RET(c, 0); }
HLE(sceIoMkdir) {
    char hp[1100]; host_path(STR(ARG(c, 0)), hp, sizeof hp);
    int r = mkdir(hp, 0755);
    RET(c, r && errno != EEXIST ? 0x80010002 : r ? 0x80010011 : 0);
}
HLE(sceIoRmdir) { char hp[1100]; host_path(STR(ARG(c, 0)), hp, sizeof hp); RET(c, rmdir(hp) ? 0x80010002 : 0); }
HLE(sceIoRemove) { char hp[1100]; host_path(STR(ARG(c, 0)), hp, sizeof hp); RET(c, unlink(hp) ? 0x80010002 : 0); }
HLE(sceIoRename) {
    char a[1100], b[1100]; host_path(STR(ARG(c, 0)), a, sizeof a); host_path(STR(ARG(c, 1)), b, sizeof b);
    RET(c, rename(a, b) ? 0x80010002 : 0);
}

typedef struct { int used; DIR *d; char path[1100]; } VDir;
static VDir dirs[64];
HLE(sceIoDopen) {
    char hp[1100], fx[1100]; host_path(STR(ARG(c, 0)), hp, sizeof hp);
    const char *p = fix_case(hp, fx, sizeof fx);
    DIR *d = opendir(p);
    if (!d) { RET(c, 0x80010002); return; }
    for (int i = 0; i < 64; i++) if (!dirs[i].used) { dirs[i].used = 1; dirs[i].d = d; snprintf(dirs[i].path, sizeof dirs[i].path, "%s", p); RET(c, 0x1000 + i); return; }
    closedir(d); RET(c, 0x80010018);
}
/* sceIoDread(fd, dirent): 1 per entry, 0 at the end */
HLE(sceIoDread) {
    uint32_t h = ARG(c, 0) - 0x1000, out = ARG(c, 1);
    if (h >= 64 || !dirs[h].used) { RET(c, 0x80010009); return; }
    struct dirent *e;
    do e = readdir(dirs[h].d); while (e && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")));
    if (!e) { RET(c, 0); return; }
    char full[1400]; snprintf(full, sizeof full, "%s/%s", dirs[h].path, e->d_name);
    struct stat st; stat(full, &st);
    put_stat(out, S_ISDIR(st.st_mode), (uint64_t)st.st_size, st.st_mtime);
    snprintf((char *)M + out + 88, 256, "%s", e->d_name);
    RET(c, 1);
}
HLE(sceIoDclose) {
    uint32_t h = ARG(c, 0) - 0x1000;
    if (h >= 64 || !dirs[h].used) { RET(c, 0x80010009); return; }
    closedir(dirs[h].d); dirs[h].used = 0; RET(c, 0);
}

/* ------------------------------------------------------------------ FIOS2
 * Every operation runs at once; an "op" is the place its result is kept for sceFiosOpSyncWait. An op whose
 * attributes (SceFiosOpAttr: deadline, pCallback at +8, pCallbackContext at +12) name a callback gets
 * SCE_FIOS_OPEVENT_COMPLETE (1) from a FIOS callback thread, as the real library does from its own thread, and
 * SCE_FIOS_OPEVENT_DELETE (2) when the op is released (sceFiosOpSyncWait, sceFiosOpDelete). Games with async file
 * schedulers (DOAX3's TFW::File) move a request on only when those arrive. */
#define FIOS_OP_BASE 0x10000
typedef struct { int used; int32_t result; int64_t count; uint32_t cb, ctx; volatile int completed_sent, deleted; } FiosOp;
static FiosOp ops[4096];
static uint32_t next_op;
static pthread_mutex_t op_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct FiosCb { uint32_t fn, ctx, op; int32_t err; struct FiosCb *next; } FiosCb;
static FiosCb *cb_head, *cb_tail;
static pthread_mutex_t cb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cb_cv = PTHREAD_COND_INITIALIZER;
static void *fios_cb_thread(void *arg) {
    (void)arg;
    CPU *cpu = cpu_new(0x10000);
    current_cpu = cpu;
    pthread_setname_np(pthread_self(), "FIOS callbacks");
    for (;;) {
        pthread_mutex_lock(&cb_lock);
        while (!cb_head) pthread_cond_wait(&cb_cv, &cb_lock);
        FiosCb *e = cb_head; cb_head = e->next; if (!cb_head) cb_tail = NULL;
        pthread_mutex_unlock(&cb_lock);
        usleep(100);   /* let the issuing thread keep the op handle first, as with real I/O latency */
        if (vrt_trace) rt_log("[fios] callback %08x(ctx %08x, op %08x, COMPLETE, %08x)", e->fn, e->ctx, e->op, e->err);
        call_guest4(cpu, e->fn, e->ctx, e->op, 1 /* SCE_FIOS_OPEVENT_COMPLETE */, (uint32_t)e->err);
        ops[e->op - FIOS_OP_BASE].completed_sent = 1;
        free(e);
    }
    return NULL;
}
static uint32_t op_done_attr(uint32_t attr, int32_t result, int64_t count) {
    pthread_mutex_lock(&op_lock);
    uint32_t k = next_op++ % 4096;
    uint32_t fn = attr ? LD32(attr + 8) : 0;
    ops[k] = (FiosOp){1, result, count, fn, fn ? LD32(attr + 12) : 0, 0, 0};
    pthread_mutex_unlock(&op_lock);
    uint32_t op = FIOS_OP_BASE + k;
    if (fn) {
        static pthread_t tid;
        FiosCb *e = calloc(1, sizeof *e);
        e->fn = fn; e->ctx = LD32(attr + 12); e->op = op; e->err = result;
        pthread_mutex_lock(&cb_lock);
        static int started;
        if (!started) { started = 1; pthread_create(&tid, NULL, fios_cb_thread, NULL); }
        if (cb_tail) cb_tail->next = e; else cb_head = e;
        cb_tail = e;
        pthread_cond_signal(&cb_cv);
        pthread_mutex_unlock(&cb_lock);
    }
    return op;
}
#define op_done(r, n) op_done_attr(ARG(c, 0), (r), (n))
static FiosOp *op_get(uint32_t op) { return op >= FIOS_OP_BASE && op < FIOS_OP_BASE + 4096 ? &ops[op - FIOS_OP_BASE] : NULL; }
/* releases an op: its callback gets SCE_FIOS_OPEVENT_DELETE on this thread, after its COMPLETE */
static void op_release(CPU *c, uint32_t op) {
    FiosOp *o = op_get(op);
    if (!o || !o->cb || o->deleted) return;
    o->deleted = 1;
    for (int i = 0; !o->completed_sent && i < 2000; i++) usleep(50);
    if (vrt_trace) rt_log("[fios] callback %08x(ctx %08x, op %08x, DELETE, %08x)", o->cb, o->ctx, op, o->result);
    uint32_t sv[4] = {c->r[0], c->r[1], c->r[2], c->r[3]};
    call_guest4(c, o->cb, o->ctx, op, 2 /* SCE_FIOS_OPEVENT_DELETE */, (uint32_t)o->result);
    c->r[0] = sv[0]; c->r[1] = sv[1]; c->r[2] = sv[2]; c->r[3] = sv[3];
}

static const char *fios_path(const char *p, char *buf, size_t n) {
    /* FIOS paths look like "/app0/..." ; mount points are the game's own */
    if (!p) return NULL;
    snprintf(buf, n, "%s", p);
    return buf;
}

HLE(sceFiosInitialize) { rt_log("[fios] initialised"); RET(c, 0); }
HLE(sceFiosTerminate) { RET(c, 0); }
HLE(sceFiosIOFilterAdd) { RET(c, 0); }
HLE(sceFiosIOFilterRemove) { RET(c, 0); }
HLE(sceFiosIOFilterPsarcDearchiver) { RET(c, 0); }
/* sceFiosArchiveGetMountBufferSizeSync(attr, path, params) */
HLE(sceFiosArchiveGetMountBufferSizeSync) { RET64(c, 4096); }
/* sceFiosArchiveMountSync(attr, &fh, archivePath, mountPoint, SceFiosBuffer buffer (stack), params) */
HLE(sceFiosArchiveMountSync) {
    char b[1024]; const char *ap = fios_path(STR(ARG(c, 2)), b, sizeof b);
    const char *mp = STR(ARG(c, 3));
    Psarc *a = NULL;
    VFile *src = NULL;
    (void)src;
    char hp[1100], fx[1100];
    host_path(ap, hp, sizeof hp);
    a = psarc_open(fix_case(hp, fx, sizeof fx), mp ? mp : "");
    if (!a) { rt_log("[fios] cannot mount %s at %s", ap ? ap : "?", mp ? mp : "?"); RET(c, 0x80820002); return; }
    pthread_mutex_lock(&archive_lock);
    int k = 0;
    while (k < 16 && archives[k]) k++;
    if (k == 16) { pthread_mutex_unlock(&archive_lock); RET(c, 0x80820001); return; }
    archives[k] = a;
    pthread_mutex_unlock(&archive_lock);
    if (ARG(c, 1)) ST32(ARG(c, 1), 0x2000 + k);
    RET(c, 0);
}
HLE(sceFiosArchiveUnmountSync) {
    uint32_t k = ARG(c, 1) - 0x2000;
    pthread_mutex_lock(&archive_lock);
    if (k < 16 && archives[k]) { close(archives[k]->fd); archives[k] = NULL; }
    pthread_mutex_unlock(&archive_lock);
    RET(c, 0);
}
HLE(sceFiosArchiveUnmount) {
    uint32_t k = ARG(c, 1) - 0x2000;
    pthread_mutex_lock(&archive_lock);
    if (k < 16 && archives[k]) { close(archives[k]->fd); archives[k] = NULL; }
    pthread_mutex_unlock(&archive_lock);
    RET(c, op_done(0, 0));
}
/* sceFiosFHOpen(attr, &fh, path, params) -> op */
HLE(sceFiosFHOpen) {
    char b[1024]; const char *p = fios_path(STR(ARG(c, 2)), b, sizeof b);
    uint32_t flags = 1;
    if (ARG(c, 3)) { uint32_t of = LD32(ARG(c, 3)) & 0xffff; if (of & 2) flags = 3 | 0x200; }   /* SCE_FIOS_O_WRITE */
    int h = vopen(p, flags);
    if (getenv("VITA_IO_LOG")) rt_log("[fios] FHOpen %s -> %s %d", STR(ARG(c, 2)), p, h);
    if (h < 0) { if (ARG(c, 1)) ST32(ARG(c, 1), 0); RET(c, op_done(0x80820005, 0)); return; }   /* SCE_FIOS_ERROR_BAD_PATH */
    if (ARG(c, 1)) ST32(ARG(c, 1), (uint32_t)h);
    RET(c, op_done(0, 0));
}
HLE(sceFiosFHOpenSync) {
    char b[1024]; const char *p = fios_path(STR(ARG(c, 2)), b, sizeof b);
    int h = vopen(p, 1);
    if (h < 0) { RET(c, 0x80820005); return; }
    if (ARG(c, 1)) ST32(ARG(c, 1), (uint32_t)h);
    RET(c, 0);
}
HLE(sceFiosFHClose) { VFile *f = file_get(ARG(c, 1)); if (f) vclose(f); RET(c, op_done(0, 0)); }
HLE(sceFiosFHCloseSync) { VFile *f = file_get(ARG(c, 1)); if (f) vclose(f); RET(c, 0); }
/* sceFiosFHRead(attr, fh, buf, length (64-bit, on the stack)) -> op */
HLE(sceFiosFHRead) {
    VFile *f = file_get(ARG(c, 1));
    if (!f) { RET(c, op_done(0x80820006, 0)); return; }
    int64_t n = vread(f, ARG(c, 2), ARG64(c, 4));
    if (getenv("VITA_IO_LOG")) rt_log("[fios] FHRead fh %u: asked %lld, got %lld; first bytes %08x %08x", ARG(c, 1), (long long)ARG64(c, 4), (long long)n,
                                      __builtin_bswap32(LD32(ARG(c, 2))), __builtin_bswap32(LD32(ARG(c, 2) + 4)));
    RET(c, op_done(n < 0 ? (int32_t)n : 0, n < 0 ? 0 : n));
}
HLE(sceFiosFHReadSync) {
    VFile *f = file_get(ARG(c, 1));
    if (!f) { RET64(c, 0xffffffff80820006ull); return; }
    RET64(c, (uint64_t)vread(f, ARG(c, 2), ARG64(c, 4)));
}
/* sceFiosFHPread(attr, fh, buf, length, offset) */
HLE(sceFiosFHPread) {
    VFile *f = file_get(ARG(c, 1));
    if (!f) { RET(c, op_done(0x80820006, 0)); return; }
    int64_t n = vpread(f, ARG(c, 2), ARG64(c, 4), ARG64(c, 6));
    RET(c, op_done(n < 0 ? (int32_t)n : 0, n < 0 ? 0 : n));
}
HLE(sceFiosFHWrite) {
    VFile *f = file_get(ARG(c, 1));
    if (!f || f->af) { RET(c, op_done(0x80820006, 0)); return; }
    ssize_t r = write(f->fd, M + ARG(c, 2), (size_t)ARG64(c, 4));
    RET(c, op_done(r < 0 ? (int32_t)0x80820008 : 0, r < 0 ? 0 : r));
}
/* sceFiosFHSeek(fh, offset (r2:r3), whence) -> new position */
HLE(sceFiosFHSeek) {
    VFile *f = file_get(ARG(c, 0));
    if (!f) { RET64(c, (uint64_t)-1); return; }
    RET64(c, (uint64_t)vseek(f, (int64_t)ARG64(c, 2), (int)ARG(c, 4)));
}
HLE(sceFiosFHTell) { VFile *f = file_get(ARG(c, 0)); RET64(c, f ? (f->af ? f->pos : (uint64_t)lseek(f->fd, 0, SEEK_CUR)) : (uint64_t)-1); }
HLE(sceFiosFHGetSize) { VFile *f = file_get(ARG(c, 0)); RET64(c, f ? vsize(f) : 0); }
HLE(sceFiosOpSyncWait) { uint32_t op = ARG(c, 0); FiosOp *o = op_get(op); int32_t r = o ? o->result : (int32_t)0x80820003; op_release(c, op); RET(c, (uint32_t)r); }
HLE(sceFiosOpSyncWaitForIO) { uint32_t op = ARG(c, 0); FiosOp *o = op_get(op); uint64_t n = o ? (uint64_t)o->count : 0; op_release(c, op); RET64(c, n); }
HLE(sceFiosOpGetActualCount) { FiosOp *o = op_get(ARG(c, 0)); RET64(c, o ? (uint64_t)o->count : 0); }
HLE(sceFiosOpGetError) { FiosOp *o = op_get(ARG(c, 0)); RET(c, o ? (uint32_t)o->result : 0); }
HLE(sceFiosOpIsDone) { RET(c, 1); }
HLE(sceFiosOpDelete) { uint32_t op = ARG(c, 0); op_release(c, op); FiosOp *o = op_get(op); if (o) o->used = 0; RET(c, 0); }
HLE(sceFiosOpCancel) { RET(c, 0); }
HLE(sceFiosExistsSync) {
    char b[1024]; const char *p = fios_path(STR(ARG(c, 1)), b, sizeof b);
    uint32_t tmp = gmalloc(96); int ok = vstat(p, tmp) == 0; gfree(tmp);
    if (ARG(c, 2)) ST8(ARG(c, 2), ok);
    RET(c, 0);
}
HLE(sceFiosStatSync) {
    char b[1024]; const char *p = fios_path(STR(ARG(c, 1)), b, sizeof b);
    uint32_t tmp = gmalloc(96), st = ARG(c, 2);
    uint32_t r = vstat(p, tmp);
    if (!r && st) {   /* SceFiosStat: fileSize (8), accessDate, modificationDate, creationDate (8 each), statFlags, ... */
        memset(M + st, 0, 48);
        ST32(st, LD32(tmp + 8)); ST32(st + 4, LD32(tmp + 12));
        ST32(st + 32, (LD32(tmp) & 0x1000) ? 1 : 0);
    }
    gfree(tmp);
    RET(c, r ? 0x80820005 : 0);
}
