#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime: input (SceCtrl, SceTouch, SceMotion), display timing, the system
 * services a game asks about (SceAppUtil, SceSysmodule, SceRtc, dialogs, NP, network), user-level threads
 * (SceUlt), fibers (SceFiber), and the audio libraries until there's sound (SceAudio, SceNgs, SceAvPlayer). */
#include "vrt.h"
#include <time.h>
#include <unistd.h>
#include <semaphore.h>
#include <sys/stat.h>
#include <dirent.h>
#include <strings.h>

/* ------------------------------------------------------------------ input */
/* SceCtrlData (32 bytes): timeStamp (8), buttons, lx, ly, rx, ry, then pressure bytes */
static void put_ctrl(uint32_t p) {
    uint32_t b = 0; uint8_t s[4] = {128, 128, 128, 128};
    platform_buttons(&b, s);
    memset(M + p, 0, 32);
    uint64_t t = vrt_usec();
    ST32(p, (uint32_t)t); ST32(p + 4, (uint32_t)(t >> 32));
    ST32(p + 8, b);
    M[p + 12] = s[0]; M[p + 13] = s[1]; M[p + 14] = s[2]; M[p + 15] = s[3];
}
/* sceCtrlPeekBufferPositive2(port, pad, count): one sample, repeated */
HLE(sceCtrlPeekBufferPositive2) { int n = (int)ARG(c, 2); for (int i = 0; i < n; i++) put_ctrl(ARG(c, 1) + 32 * i); RET(c, (uint32_t)n); }
HLE_ALIAS(sceCtrlPeekBufferPositive, sceCtrlPeekBufferPositive2)
HLE_ALIAS(sceCtrlReadBufferPositive, sceCtrlPeekBufferPositive2)
HLE_ALIAS(sceCtrlReadBufferPositive2, sceCtrlPeekBufferPositive2)
HLE(sceCtrlSetSamplingMode) { RET(c, 0); }
HLE(sceCtrlSetSamplingModeExt) { RET(c, 0); }

/* SceTouchData: timeStamp (8), status, reportNum, report[8] of {id, force, x (16), y (16), reserved[8], info (16)} */
HLE(sceTouchPeek) {
    uint32_t port = ARG(c, 0), p = ARG(c, 1);
    int n = (int)ARG(c, 2);
    for (int k = 0; k < n; k++, p += 16 + 8 * 16) {
        int xs[8], ys[8];
        int cnt = platform_touch((int)port, xs, ys, 8);
        memset(M + p, 0, 16 + 8 * 16);
        uint64_t t = vrt_usec();
        ST32(p, (uint32_t)t); ST32(p + 4, (uint32_t)(t >> 32));
        ST32(p + 12, (uint32_t)cnt);
        for (int i = 0; i < cnt; i++) {
            uint32_t r = p + 16 + 16 * i;
            M[r] = (uint8_t)i; M[r + 1] = 128;
            ST16(r + 2, (uint32_t)xs[i]); ST16(r + 4, (uint32_t)ys[i]);
        }
    }
    RET(c, (uint32_t)n);
}
HLE_ALIAS(sceTouchRead, sceTouchPeek)
HLE(sceTouchSetSamplingState) { RET(c, 0); }
/* SceTouchPanelInfo: minAaX, minAaY, maxAaX, maxAaY, minDispX, minDispY, maxDispX, maxDispY (16 bits each),
   minForce, maxForce (8 bits) */
HLE(sceTouchGetPanelInfo) {
    uint32_t p = ARG(c, 1);
    int back = ARG(c, 0) == 1;
    memset(M + p, 0, 32);
    ST16(p, 0); ST16(p + 2, back ? 108 : 0); ST16(p + 4, 1919); ST16(p + 6, back ? 889 : 1087);
    ST16(p + 8, 0); ST16(p + 10, back ? 108 : 0); ST16(p + 12, 1919); ST16(p + 14, back ? 889 : 1087);
    M[p + 16] = 1; M[p + 17] = 128;
    RET(c, 0);
}
/* SceMotionState (0xF8 bytes): timestamp, acceleration (vec3, at 4), angularVelocity (vec3, at 16), reserved, deviceQuat
   (at 40), rotationMatrix (at 56), nedMatrix (at 120), ...; the device lies flat */
HLE(sceMotionGetState) {
    uint32_t p = ARG(c, 0);
    memset(M + p, 0, 0xf8);
    ST32(p, (uint32_t)vrt_usec());
    ST32(p + 12, f2u(-1.0f));   /* gravity along -Z */
    ST32(p + 52, f2u(1.0f));    /* identity quaternion */
    for (int k = 0; k < 4; k++) { ST32(p + 56 + 20 * k, f2u(1.0f)); ST32(p + 120 + 20 * k, f2u(1.0f)); }
    RET(c, 0);
}
HLE(sceMotionStartSampling) { RET(c, 0); }
HLE(sceMotionStopSampling) { RET(c, 0); }
HLE(sceMotionReset) { RET(c, 0); }
HLE(sceSystemGestureInitializePrimitiveTouchRecognizer) { RET(c, 0); }
HLE(sceSystemGestureFinalizePrimitiveTouchRecognizer) { RET(c, 0); }
HLE(sceSystemGestureCreateTouchRecognizer) { RET(c, 0); }
HLE(sceSystemGestureUpdatePrimitiveTouchRecognizer) { RET(c, 0); }
HLE(sceSystemGestureUpdateTouchRecognizer) { RET(c, 0); }
HLE(sceSystemGestureGetPrimitiveTouchEvents) { if (ARG(c, 3)) ST32(ARG(c, 3), 0); RET(c, 0); }
HLE(sceSystemGestureGetTouchEventsCount) { RET(c, 0); }
HLE(sceSystemGestureGetTouchEventByIndex) { RET(c, 0x80540006); }

/* ------------------------------------------------------------------ display timing (frames are presented by gxm.cpp) */
/* vblanks on a fixed 60 Hz clock (59.94, as the Vita's screen), counted from the start */
#define VBLANK_US 16683ull
static uint64_t vblank_t0;
static uint64_t vcount_now(void) {
    if (!vblank_t0) vblank_t0 = vrt_usec();
    return (vrt_usec() - vblank_t0) / VBLANK_US;
}
static void wait_vcount(uint64_t target) {   /* until vblank number target has begun */
    for (;;) {
        uint64_t now = vrt_usec(), at = vblank_t0 + target * VBLANK_US;
        if (now >= at) return;
        usleep((useconds_t)(at - now));
    }
}
void vrt_wait_vblank(void) { wait_vcount(vcount_now() + 1); }
/* the Multi waits: n vblanks after this thread's previous Multi wait (or the next, if that's gone by), so a game
   that waits 2 a frame runs at 30 fps when its frames take less than two vblanks. A plain wait (and waiting for
   a frame buffer to be shown) is the next vblank and leaves that count alone: DOAX3's display callback waits
   Multi(2), sets the frame buffer, then waits for it to be shown, and is 30 fps on a Vita. */
static __thread uint64_t last_multi;
static void wait_vblank_multi(uint32_t n) {
    uint64_t now = vcount_now(), target = last_multi + (n ? n : 1);
    if (target <= now) target = now + 1;
    wait_vcount(target);
    last_multi = target;
}
HLE(sceDisplayGetRefreshRate) { ST32(ARG(c, 0), f2u(59.94f)); RET(c, 0); }
HLE(sceDisplayGetVcount) { RET(c, (uint32_t)vcount_now()); }
HLE(sceDisplayWaitVblankStart) { vrt_wait_vblank(); RET(c, 0); }
HLE_ALIAS(sceDisplayWaitVblankStartCB, sceDisplayWaitVblankStart)
HLE_ALIAS(sceDisplayWaitSetFrameBuf, sceDisplayWaitVblankStart)
HLE_ALIAS(sceDisplayWaitSetFrameBufCB, sceDisplayWaitVblankStart)
HLE(sceDisplayWaitVblankStartMulti) { wait_vblank_multi(ARG(c, 0)); RET(c, 0); }
HLE_ALIAS(sceDisplayWaitVblankStartMultiCB, sceDisplayWaitVblankStartMulti)
HLE_ALIAS(sceDisplayWaitSetFrameBufMulti, sceDisplayWaitVblankStartMulti)
HLE_ALIAS(sceDisplayWaitSetFrameBufMultiCB, sceDisplayWaitVblankStartMulti)

/* ------------------------------------------------------------------ system services */
HLE(sceSysmoduleLoadModule) { if (vrt_trace) rt_log("[sysmodule] load %#x", ARG(c, 0)); RET(c, 0); }
HLE(sceSysmoduleUnloadModule) { RET(c, 0); }
HLE(sceSysmoduleIsLoaded) { RET(c, 0); }
HLE(sceSysmoduleLoadModuleInternal) { RET(c, 0); }
HLE(scePowerSetConfigurationMode) { RET(c, 0); }
HLE(scePowerSetArmClockFrequency) { RET(c, 0); }
HLE(scePowerSetGpuClockFrequency) { RET(c, 0); }
HLE(scePowerGetBatteryLifePercent) { RET(c, 100); }
HLE(scePowerIsPowerOnline) { RET(c, 1); }

/* sceAppUtilInit(initParam, bootParam) */
HLE(sceAppUtilInit) { if (ARG(c, 1)) memset(M + ARG(c, 1), 0, 0x28); RET(c, 0); }
HLE(sceAppUtilShutdown) { RET(c, 0); }
/* system parameters: 1 language, 2 enter button, 3 username (string), 4 date format, 5 time format, 6 time zone,
   7 summer time */
HLE(sceAppUtilSystemParamGetInt) {
    uint32_t id = ARG(c, 0), v = 0;
    switch (id) { case 1: v = 1; break; case 2: v = 1; break; case 4: v = 2; break; case 5: v = 0; break; default: v = 0; }
    ST32(ARG(c, 1), v);
    RET(c, 0);
}
HLE(sceAppUtilSystemParamGetString) {
    const char *s = ARG(c, 0) == 3 ? "Player" : "";
    snprintf((char *)M + ARG(c, 1), ARG(c, 2), "%s", s);
    RET(c, 0);
}
HLE(sceAppUtilAppParamGetInt) { ST32(ARG(c, 1), 0); RET(c, 0); }
HLE(sceAppUtilReceiveAppEvent) { if (ARG(c, 0)) memset(M + ARG(c, 0), 0, 64); RET(c, 0); }
/* Downloadable content: sceAppUtilDrmOpen(dirName, mountPoint) makes addcont0:<dirName> readable on a Vita (its
   files are decrypted as they're read); here the items are already plain files in the save folder's addcont (Add DLC
   in the app). dirName: SceAppUtilDrmAddcontId, the item's folder name (16 characters and a 0). It's there if its
   folder has something in it, as on Vita3K. */
#define APPUTIL_ERROR_PARAMETER 0x80100600u
#define APPUTIL_ERROR_NOT_MOUNTED 0x80100605u
#define ERROR_ENOENT 0x80010002u
static int addcont_present(uint32_t dir_name, char *name, size_t n) {
    snprintf(name, n, "%.16s", STR(dir_name));
    char g[64], h[1200];
    snprintf(g, sizeof g, "addcont0:%s", name);
    host_path(g, h, sizeof h);
    DIR *d = opendir(h);
    if (!d) {   /* the folder's case may differ */
        char base[1100];
        host_path("addcont0:", base, sizeof base);
        DIR *b = opendir(base);
        struct dirent *e;
        while (b && (e = readdir(b))) if (!strcasecmp(e->d_name, name)) { snprintf(name, n, "%s", e->d_name); break; }
        if (b) closedir(b);
        snprintf(g, sizeof g, "addcont0:%s", name);
        host_path(g, h, sizeof h);
        d = opendir(h);
    }
    if (!d) return 0;
    int any = 0;
    struct dirent *e;
    while ((e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { any = 1; break; }
    closedir(d);
    return any;
}
HLE(sceAppUtilDrmOpen) {
    if (!ARG(c, 0)) { RET(c, APPUTIL_ERROR_PARAMETER); return; }
    char name[64];
    int ok = addcont_present(ARG(c, 0), name, sizeof name);
    rt_log("[dlc] the game asks for %s: %s", name, ok ? "installed" : "not installed");
    RET(c, ok ? 0 : ERROR_ENOENT);
}
HLE(sceAppUtilDrmClose) {
    if (!ARG(c, 0)) { RET(c, APPUTIL_ERROR_PARAMETER); return; }
    char name[64];
    RET(c, addcont_present(ARG(c, 0), name, sizeof name) ? 0 : APPUTIL_ERROR_NOT_MOUNTED);
}
HLE(sceAppUtilAddcontMount) { RET(c, 0); }
HLE(sceAppUtilAddcontUmount) { RET(c, 0); }
HLE(sceAppUtilStoreBrowse) { RET(c, 0); }
HLE(sceAppUtilBgdlGetStatus) { if (ARG(c, 0)) memset(M + ARG(c, 0), 0, 16); RET(c, 0); }
HLE(sceAppUtilPhotoMount) { RET(c, 0); }
HLE(sceAppUtilPhotoUmount) { RET(c, 0); }
/* save data: the slot's parameters live in savedata/SLOT<n>.param (SceAppUtilSaveDataSlotParam, 1072 bytes) */
#define SLOT_PARAM_SIZE 1072
static void slot_file(uint32_t slot, char *buf, size_t n) {
    char d[1100]; snprintf(d, sizeof d, "%s/savedata", vrt_save_path); mkdir(d, 0755);
    snprintf(buf, n, "%s/SLOT%u.param", d, slot);
}
HLE(sceAppUtilSaveDataSlotGetParam) {
    char f[1200]; slot_file(ARG(c, 0), f, sizeof f);
    FILE *fp = fopen(f, "rb");
    if (!fp) { RET(c, 0x80100682); return; }   /* SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND */
    size_t got = fread(M + ARG(c, 1), 1, SLOT_PARAM_SIZE, fp); (void)got;
    fclose(fp);
    RET(c, 0);
}
HLE(sceAppUtilSaveDataSlotSetParam) {
    char f[1200]; slot_file(ARG(c, 0), f, sizeof f);
    FILE *fp = fopen(f, "wb");
    if (fp) { fwrite(M + ARG(c, 1), 1, SLOT_PARAM_SIZE, fp); fclose(fp); }
    RET(c, 0);
}
HLE(sceAppUtilSaveDataSlotCreate) {
    char f[1200]; slot_file(ARG(c, 0), f, sizeof f);
    FILE *fp = fopen(f, "wb");
    if (fp) { if (ARG(c, 1)) fwrite(M + ARG(c, 1), 1, SLOT_PARAM_SIZE, fp); fclose(fp); }
    RET(c, 0);
}
HLE(sceAppUtilSaveDataSlotDelete) { char f[1200]; slot_file(ARG(c, 0), f, sizeof f); unlink(f); RET(c, 0); }
/* sceAppUtilSaveDataDataSave(slot, files, fileNum, mountPoint, requiredSizeKB): files are
   SceAppUtilSaveDataDataSaveItem {dataPath, buf, pad, offset (8), mode, reserved[36]} (56 bytes) */
HLE(sceAppUtilSaveDataDataSave) {
    uint32_t slot = ARG(c, 0), items = ARG(c, 1), n = ARG(c, 2);
    if (slot) {
        uint32_t sp = ARG(c, 0);
        (void)sp;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t it = items + 56 * i;
        const char *path = STR(LD32(it));
        uint32_t buf = LD32(it + 4), size = LD32(it + 8);
        uint64_t off = LD32(it + 16) | (uint64_t)LD32(it + 20) << 32;
        uint32_t mode = LD32(it + 24);
        if (!path) continue;
        char g[600], hp[1100];
        snprintf(g, sizeof g, "savedata0:%s", path);
        host_path(g, hp, sizeof hp);
        if (mode == 2) { mkdir(hp, 0755); continue; }   /* a directory */
        FILE *fp = fopen(hp, off ? "r+b" : "wb");
        if (!fp) fp = fopen(hp, "wb");
        if (!fp) continue;
        if (buf) { fseek(fp, (long)off, SEEK_SET); fwrite(M + buf, 1, size, fp); }
        fclose(fp);
        rt_log("[save] %s (%u bytes)", path, size);
    }
    RET(c, 0);
}
HLE(sceAppUtilSaveDataDataRemove) { RET(c, 0); }
HLE(sceAppUtilSaveDataMount) { RET(c, 0); }
HLE(sceAppUtilSaveDataUmount) { RET(c, 0); }
HLE(sceAppUtilSaveDataGetQuota) { RET(c, 0); }
HLE(_sceAppMgrGetAppState) { if (ARG(c, 0)) memset(M + ARG(c, 0), 0, ARG(c, 1)); RET(c, 0); }
HLE(sceAppMgrReceiveSystemEvent) { RET(c, 0x80801018); }
HLE(sceAppMgrAcquireBgmPort) { RET(c, 0); }
HLE(sceAppMgrReleaseBgmPort) { RET(c, 0); }

/* dialogs: none is ever shown; each finishes at once with "OK" */
#define DIALOG_OK(name) HLE(name##Init) { RET(c, 0); } HLE(name##Term) { RET(c, 0); } \
    HLE(name##GetStatus) { RET(c, 2); } HLE(name##GetResult) { if (ARG(c, 0)) { memset(M + ARG(c, 0), 0, 32); } RET(c, 0); }
DIALOG_OK(sceMsgDialog)
DIALOG_OK(sceNetCheckDialog)
DIALOG_OK(sceNpTrophySetupDialog)
DIALOG_OK(sceSaveDataDialog)
DIALOG_OK(sceStoreCheckoutDialog)
DIALOG_OK(sceImeDialog)
HLE(sceSaveDataDialogFinish) { RET(c, 0); }
HLE(sceSaveDataDialogGetSubStatus) { RET(c, 0); }
HLE(sceSaveDataDialogContinue) { RET(c, 0); }
HLE(sceMsgDialogClose) { RET(c, 0); }
HLE(sceCommonDialogUpdate) { RET(c, 0); }
HLE(sceCommonDialogSetConfigParam) { RET(c, 0); }

/* time (SceDateTime: year, month, day, hour, minute, second (16 bits each), microsecond (32)) */
static uint64_t tick_of_time(time_t t, uint32_t us) { return ((uint64_t)t + 62135596800ull) * 1000000ull + us; }
static void put_dt(uint32_t p, struct tm *tm, uint32_t us) {
    ST16(p, (uint32_t)tm->tm_year + 1900); ST16(p + 2, (uint32_t)tm->tm_mon + 1); ST16(p + 4, (uint32_t)tm->tm_mday);
    ST16(p + 6, (uint32_t)tm->tm_hour); ST16(p + 8, (uint32_t)tm->tm_min); ST16(p + 10, (uint32_t)tm->tm_sec); ST32(p + 12, us);
}
static time_t dt_to_time(uint32_t p, uint32_t *us) {
    struct tm tm = {0};
    tm.tm_year = (int)LD16(p) - 1900; tm.tm_mon = (int)LD16(p + 2) - 1; tm.tm_mday = (int)LD16(p + 4);
    tm.tm_hour = (int)LD16(p + 6); tm.tm_min = (int)LD16(p + 8); tm.tm_sec = (int)LD16(p + 10);
    if (us) *us = LD32(p + 12);
    return timegm(&tm);
}
HLE(sceRtcGetCurrentClock) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    time_t t = ts.tv_sec + (int32_t)ARG(c, 1) * 60; struct tm tm; gmtime_r(&t, &tm);
    put_dt(ARG(c, 0), &tm, (uint32_t)(ts.tv_nsec / 1000)); RET(c, 0);
}
HLE(sceRtcGetCurrentClockLocalTime) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm; localtime_r(&ts.tv_sec, &tm);
    put_dt(ARG(c, 0), &tm, (uint32_t)(ts.tv_nsec / 1000)); RET(c, 0);
}
HLE(sceRtcGetCurrentTick) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t t = tick_of_time(ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000));
    ST32(ARG(c, 0), (uint32_t)t); ST32(ARG(c, 0) + 4, (uint32_t)(t >> 32)); RET(c, 0);
}
HLE(sceRtcGetTick) {
    uint32_t us; time_t t = dt_to_time(ARG(c, 0), &us);
    uint64_t k = tick_of_time(t, us);
    ST32(ARG(c, 1), (uint32_t)k); ST32(ARG(c, 1) + 4, (uint32_t)(k >> 32)); RET(c, 0);
}
HLE(sceRtcSetTick) {
    uint64_t k = LD32(ARG(c, 1)) | (uint64_t)LD32(ARG(c, 1) + 4) << 32;
    time_t t = (time_t)(k / 1000000ull - 62135596800ull);
    struct tm tm; gmtime_r(&t, &tm);
    put_dt(ARG(c, 0), &tm, (uint32_t)(k % 1000000ull)); RET(c, 0);
}
HLE(sceRtcGetTickResolution) { RET(c, 1000000); }
HLE(sceRtcGetDayOfWeek) {
    struct tm tm = {0}; tm.tm_year = (int)ARG(c, 0) - 1900; tm.tm_mon = (int)ARG(c, 1) - 1; tm.tm_mday = (int)ARG(c, 2);
    timegm(&tm); RET(c, (uint32_t)tm.tm_wday);
}
HLE(sceRtcConvertUtcToLocalTime) {
    uint64_t k = LD32(ARG(c, 0)) | (uint64_t)LD32(ARG(c, 0) + 4) << 32;
    time_t t = (time_t)(k / 1000000ull - 62135596800ull);
    struct tm tm; localtime_r(&t, &tm);
    uint64_t l = k + (uint64_t)((int64_t)tm.tm_gmtoff * 1000000);
    ST32(ARG(c, 1), (uint32_t)l); ST32(ARG(c, 1) + 4, (uint32_t)(l >> 32)); RET(c, 0);
}
HLE(sceRtcGetWin32FileTime) {
    uint32_t us; time_t t = dt_to_time(ARG(c, 0), &us);
    uint64_t ft = ((uint64_t)t + 11644473600ull) * 10000000ull + us * 10ull;
    ST32(ARG(c, 1), (uint32_t)ft); ST32(ARG(c, 1) + 4, (uint32_t)(ft >> 32)); RET(c, 0);
}

/* NP (PSN): signed out, trophies kept locally */
HLE(sceNpInit) { RET(c, 0); }
HLE(sceNpTerm) { RET(c, 0); }
HLE(sceNpCheckCallback) { RET(c, 0); }
HLE(sceNpRegisterServiceStateCallback) { RET(c, 0); }
HLE(sceNpManagerGetNpId) { memset(M + ARG(c, 0), 0, 36); snprintf((char *)M + ARG(c, 0), 17, "Player"); RET(c, 0); }
HLE(sceNpManagerGetState) { if (ARG(c, 0)) ST32(ARG(c, 0), 1); RET(c, 0); }   /* signed out */
HLE(sceNpAuthInit) { RET(c, 0); }
HLE(sceNpAuthTerm) { RET(c, 0); }
HLE(sceNpAuthCreateStartRequest) { RET(c, 0x80550302); }
HLE(sceNpAuthDestroyRequest) { RET(c, 0); }
HLE(sceNpAuthGetTicket) { RET(c, 0x80550302); }
HLE(sceNpAuthGetEntitlementById) { RET(c, 0x80550302); }
HLE(sceNpTusInit) { RET(c, 0); }
HLE(sceNpTusTerm) { RET(c, 0); }
HLE(sceNpTusCreateTitleCtx) { RET(c, 0x80550302); }
HLE(sceNpTusDeleteTitleCtx) { RET(c, 0); }
HLE(sceNpTusCreateRequest) { RET(c, 0x80550302); }
HLE(sceNpTusDeleteRequest) { RET(c, 0); }
HLE(sceNpTusGetData) { RET(c, 0x80550302); }
HLE(sceNpTusSetData) { RET(c, 0x80550302); }
HLE(sceNpTssGetData) { RET(c, 0x80550302); }
HLE(sceNpCommerce2Init) { RET(c, 0); }
HLE(sceNpCommerce2Term) { RET(c, 0); }
HLE(sceNpTrophyInit) { RET(c, 0); }
HLE(sceNpTrophyTerm) { RET(c, 0); }
HLE(sceNpTrophyCreateContext) { ST32(ARG(c, 0), 1); RET(c, 0); }
HLE(sceNpTrophyDestroyContext) { RET(c, 0); }
HLE(sceNpTrophyCreateHandle) { ST32(ARG(c, 0), 1); RET(c, 0); }
HLE(sceNpTrophyDestroyHandle) { RET(c, 0); }
/* sceNpTrophyUnlockTrophy(context, handle, trophyId, &platinumId) */
HLE(sceNpTrophyUnlockTrophy) {
    rt_log("[trophy] unlocked trophy %d", (int)ARG(c, 2));
    char f[1100]; snprintf(f, sizeof f, "%s/trophies.txt", vrt_save_path);
    FILE *fp = fopen(f, "a"); if (fp) { fprintf(fp, "%d %ld\n", (int)ARG(c, 2), (long)time(NULL)); fclose(fp); }
    if (ARG(c, 3)) ST32(ARG(c, 3), 0xffffffffu);
    RET(c, 0);
}
HLE(sceNetInit) { RET(c, 0); }
HLE(sceNetTerm) { RET(c, 0); }
HLE(sceNetCtlInit) { RET(c, 0); }
HLE(sceNetCtlTerm) { RET(c, 0); }
HLE(sceNetCtlInetGetState) { if (ARG(c, 0)) ST32(ARG(c, 0), 0); RET(c, 0); }
HLE(sceHttpInit) { RET(c, 0); }
HLE(sceHttpTerm) { RET(c, 0); }
HLE(sceSslInit) { RET(c, 0); }
HLE(sceSslTerm) { RET(c, 0); }
HLE(sceJpegEncoderGetContextSize) { RET(c, 1024); }
HLE(sceJpegEncoderInitWithParam) { RET(c, 0x80650001); }
HLE(sceJpegEncoderEnd) { RET(c, 0); }
HLE(sceJpegEncoderEncode) { RET(c, 0x80650001); }
HLE(sceJpegEncoderCsc) { RET(c, 0x80650001); }
HLE(sceJpegEncoderSetCompressionRatio) { RET(c, 0); }
HLE(scePhotoExportFromData) { RET(c, 0x80101a01); }

/* ------------------------------------------------------------------ fibers
 * A fiber is a host thread with the fiber's guest stack; only one of a thread's fibers runs at a time, handing
 * over with semaphores. */
typedef struct Fiber {
    uint32_t guest, entry, arg_init, ctx, ctx_size;
    pthread_t tid; int started, ended;
    sem_t go;
    struct Fiber *back;         /* who to wake when this one returns */
    uint32_t arg_run, *ret_to;  /* the argument passed when switching to it */
    CPU *cpu;
    sem_t *caller_sem;
} Fiber;
typedef struct { sem_t s; uint32_t ret_arg; } ThreadWaiter;
static __thread Fiber *cur_fiber;
static __thread ThreadWaiter *thread_waiter;
#define FIBER_MAGIC 0x46494252u
static Fiber *fiber_of(uint32_t g) { return g && LD32(g) == FIBER_MAGIC ? *(Fiber **)(M + g + 8) : NULL; }

static void *fiber_main(void *arg) {
    Fiber *f = arg;
    sem_wait(&f->go);
    cur_fiber = f;
    current_cpu = f->cpu;
    call_guest4(f->cpu, f->entry, f->arg_init, f->arg_run, 0, 0);
    /* a fiber's entry must not return */
    rt_fatal(f->cpu, "fiber entry returned");
    return NULL;
}
/* _sceFiberInitializeImpl(fiber, name, entry, argOnInit, addrContext, sizeContext, params, buildVersion) */
HLE(_sceFiberInitializeImpl) {
    uint32_t g = ARG(c, 0);
    Fiber *f = calloc(1, sizeof *f);
    f->guest = g; f->entry = ARG(c, 2); f->arg_init = ARG(c, 3); f->ctx = ARG(c, 4); f->ctx_size = ARG(c, 5);
    sem_init(&f->go, 0, 0);
    f->cpu = calloc(1, sizeof(CPU));
    f->cpu->ex_addr = 0xffffffffu;
    f->cpu->r[13] = (f->ctx + f->ctx_size - 16) & ~7u;
    memset(M + g, 0, 128);
    ST32(g, FIBER_MAGIC);
    *(Fiber **)(M + g + 8) = f;
    if (vrt_trace) rt_log("[fiber] init %08x entry %08x stack %#x", g, f->entry, f->ctx_size);
    RET(c, 0);
}
HLE(sceFiberFinalize) { RET(c, 0); }
static void fiber_go(Fiber *f, uint32_t arg) {
    f->arg_run = arg;
    if (!f->started) {
        f->started = 1;
        pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8u << 20);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&f->tid, &at, fiber_main, f);
        pthread_attr_destroy(&at);
    } else {
        f->cpu->r[0] = arg;   /* what the switch that suspended it returns through argOnRun */
    }
    sem_post(&f->go);
}
/* sceFiberRun(fiber, argOnRunTo, &argOnReturn): from a thread, runs the fiber until it returns to the thread */
HLE(sceFiberRun) {
    Fiber *f = fiber_of(ARG(c, 0));
    if (!f) { RET(c, 0x80590001); return; }
    ThreadWaiter w; sem_init(&w.s, 0, 0); w.ret_arg = 0;
    ThreadWaiter *saved = thread_waiter;
    thread_waiter = &w;
    f->caller_sem = &w.s;
    *(ThreadWaiter **)(M + ARG(c, 0) + 16) = &w;
    fiber_go(f, ARG(c, 1));
    sem_wait(&w.s);
    thread_waiter = saved;
    if (ARG(c, 2)) ST32(ARG(c, 2), w.ret_arg);
    RET(c, 0);
}
/* sceFiberSwitch(fiber, argOnRunTo, &argOnRun): from a fiber, to another fiber */
HLE(sceFiberSwitch) {
    Fiber *to = fiber_of(ARG(c, 0)), *me = cur_fiber;
    if (!to || !me) { RET(c, 0x80590001); return; }
    to->caller_sem = me->caller_sem;
    *(ThreadWaiter **)(M + to->guest + 16) = *(ThreadWaiter **)(M + me->guest + 16);
    uint32_t pout = ARG(c, 2);
    fiber_go(to, ARG(c, 1));
    sem_wait(&me->go);
    if (pout) ST32(pout, me->arg_run);
    RET(c, 0);
}
/* sceFiberReturnToThread(argOnReturn, &argOnRun) */
HLE(sceFiberReturnToThread) {
    Fiber *me = cur_fiber;
    if (!me) { RET(c, 0x80590001); return; }
    ThreadWaiter *w = *(ThreadWaiter **)(M + me->guest + 16);
    uint32_t pout = ARG(c, 1);
    w->ret_arg = ARG(c, 0);
    sem_post(&w->s);
    sem_wait(&me->go);
    if (pout) ST32(pout, me->arg_run);
    RET(c, 0);
}
HLE(sceFiberStopContextSizeCheck) { RET(c, 0); }
HLE(sceFiberStartContextSizeCheck) { RET(c, 0); }
HLE(sceFiberGetSelf) { if (ARG(c, 0)) ST32(ARG(c, 0), cur_fiber ? cur_fiber->guest : 0); RET(c, cur_fiber ? 0 : 0x80590006); }

/* ------------------------------------------------------------------ user-level threads (SceUlt) as host threads */
#define ULT_MAGIC 0x554c5448u
typedef struct { uint32_t entry, arg; CPU *cpu; pthread_t tid; int done; uint32_t status; pthread_mutex_t m; pthread_cond_t cv; } Ult;
typedef struct { uint32_t size; pthread_mutex_t m; pthread_cond_t cv; uint8_t *buf; uint32_t head, count, cap; } UltQueue;
static void *ult_main(void *arg) {
    Ult *u = arg;
    current_cpu = u->cpu;
    uint32_t st = call_guest4(u->cpu, u->entry, u->arg, 0, 0, 0);
    pthread_mutex_lock(&u->m); u->done = 1; u->status = st; pthread_cond_broadcast(&u->cv); pthread_mutex_unlock(&u->m);
    return NULL;
}
HLE(sceUltUlthreadRuntimeGetWorkAreaSize) { RET(c, 1024); }
HLE(_sceUltUlthreadRuntimeOptParamInitialize) { if (ARG(c, 0)) memset(M + ARG(c, 0), 0, 128); RET(c, 0); }
HLE(_sceUltUlthreadRuntimeCreate) { RET(c, 0); }
HLE(sceUltUlthreadRuntimeDestroy) { RET(c, 0); }
/* _sceUltUlthreadCreate(ulthread, name, entry, arg, context, contextSize, runtime, optParam) */
HLE(_sceUltUlthreadCreate) {
    uint32_t g = ARG(c, 0);
    Ult *u = calloc(1, sizeof *u);
    u->entry = ARG(c, 2); u->arg = ARG(c, 3);
    pthread_mutex_init(&u->m, NULL); pthread_cond_init(&u->cv, NULL);
    u->cpu = calloc(1, sizeof(CPU));
    u->cpu->ex_addr = 0xffffffffu;
    uint32_t ctx = ARG(c, 4), size = ARG(c, 5);
    if (ctx && size >= 0x1000) u->cpu->r[13] = (ctx + size - 16) & ~7u;
    else { free(u->cpu); u->cpu = cpu_new(0x40000); }
    memset(M + g, 0, 64);
    ST32(g, ULT_MAGIC);
    *(Ult **)(M + g + 8) = u;
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&u->tid, &at, ult_main, u);
    pthread_attr_destroy(&at);
    RET(c, 0);
}
HLE(sceUltUlthreadJoin) {
    uint32_t g = ARG(c, 0);
    if (LD32(g) != ULT_MAGIC) { RET(c, 0x80570002); return; }
    Ult *u = *(Ult **)(M + g + 8);
    pthread_mutex_lock(&u->m);
    while (!u->done) pthread_cond_wait(&u->cv, &u->m);
    pthread_mutex_unlock(&u->m);
    if (ARG(c, 1)) ST32(ARG(c, 1), u->status);
    RET(c, 0);
}
HLE(sceUltUlthreadExit) { rt_fatal(c, "sceUltUlthreadExit"); }
HLE(sceUltUlthreadYield) { sched_yield(); RET(c, 0); }
HLE(sceUltWaitingQueueResourcePoolGetWorkAreaSize) { RET(c, 1024); }
HLE(_sceUltWaitingQueueResourcePoolCreate) { RET(c, 0); }
HLE(sceUltWaitingQueueResourcePoolDestroy) { RET(c, 0); }
HLE(sceUltQueueDataResourcePoolGetWorkAreaSize) { RET(c, 1024); }
/* _sceUltQueueDataResourcePoolCreate(pool, name, numData, dataSize, numQueueObject, waitingPool, workArea, optParam) */
HLE(_sceUltQueueDataResourcePoolCreate) { ST32(ARG(c, 0), ARG(c, 2)); RET(c, 0); }
HLE(sceUltQueueDataResourcePoolDestroy) { RET(c, 0); }
/* _sceUltQueueCreate(queue, name, dataSize, waitingPool, dataPool, optParam) */
HLE(_sceUltQueueCreate) {
    uint32_t g = ARG(c, 0);
    UltQueue *q = calloc(1, sizeof *q);
    q->size = ARG(c, 2);
    q->cap = 1024;
    q->buf = malloc((size_t)q->size * q->cap);
    pthread_mutex_init(&q->m, NULL); pthread_cond_init(&q->cv, NULL);
    memset(M + g, 0, 64);
    ST32(g, ULT_MAGIC + 1);
    *(UltQueue **)(M + g + 8) = q;
    RET(c, 0);
}
static UltQueue *uq_of(uint32_t g) { return LD32(g) == ULT_MAGIC + 1 ? *(UltQueue **)(M + g + 8) : NULL; }
HLE(sceUltQueueDestroy) { RET(c, 0); }
HLE(sceUltQueuePush) {
    UltQueue *q = uq_of(ARG(c, 0));
    if (!q) { RET(c, 0x80570002); return; }
    pthread_mutex_lock(&q->m);
    if (q->count == q->cap) {   /* grow */
        uint8_t *nb = malloc((size_t)q->size * q->cap * 2);
        for (uint32_t i = 0; i < q->count; i++) memcpy(nb + (size_t)i * q->size, q->buf + (size_t)((q->head + i) % q->cap) * q->size, q->size);
        free(q->buf); q->buf = nb; q->head = 0; q->cap *= 2;
    }
    memcpy(q->buf + (size_t)((q->head + q->count) % q->cap) * q->size, M + ARG(c, 1), q->size);
    q->count++;
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->m);
    RET(c, 0);
}
HLE(sceUltQueuePop) {
    UltQueue *q = uq_of(ARG(c, 0));
    if (!q) { RET(c, 0x80570002); return; }
    pthread_mutex_lock(&q->m);
    while (!q->count) pthread_cond_wait(&q->cv, &q->m);
    memcpy(M + ARG(c, 1), q->buf + (size_t)q->head * q->size, q->size);
    q->head = (q->head + 1) % q->cap; q->count--;
    pthread_mutex_unlock(&q->m);
    RET(c, 0);
}
HLE(sceUltQueueTryPop) {
    UltQueue *q = uq_of(ARG(c, 0));
    if (!q) { RET(c, 0x80570002); return; }
    pthread_mutex_lock(&q->m);
    if (!q->count) { pthread_mutex_unlock(&q->m); RET(c, 0x80570005); return; }
    memcpy(M + ARG(c, 1), q->buf + (size_t)q->head * q->size, q->size);
    q->head = (q->head + 1) % q->cap; q->count--;
    pthread_mutex_unlock(&q->m);
    RET(c, 0);
}

/* ------------------------------------------------------------------ audio, until there's sound: ports keep time */
typedef struct { int used; uint32_t len, freq, ch; uint64_t next; } APort;
static APort aports[8];
/* sceAudioOutOpenPort(type, len, freq, mode) */
HLE(sceAudioOutOpenPort) {
    for (int i = 0; i < 8; i++) if (!aports[i].used) {
        aports[i] = (APort){1, ARG(c, 1), ARG(c, 2), ARG(c, 3) ? 2 : 1, 0};
        RET(c, (uint32_t)i + 1); return;
    }
    RET(c, 0x80260005);
}
HLE(sceAudioOutReleasePort) { uint32_t k = ARG(c, 0) - 1; if (k < 8) aports[k].used = 0; RET(c, 0); }
HLE(sceAudioOutOutput) {
    uint32_t k = ARG(c, 0) - 1;
    if (k >= 8 || !aports[k].used) { RET(c, 0x80260003); return; }
    APort *p = &aports[k];
    uint64_t dur = (uint64_t)p->len * 1000000ull / (p->freq ? p->freq : 48000), now = vrt_usec();
    if (!p->next || p->next + 100000 < now) p->next = now;
    p->next += dur;
    if (p->next > now) usleep((useconds_t)(p->next - now));
    RET(c, 0);
}
HLE(sceAudioOutSetVolume) { RET(c, 0); }
HLE(sceAudioOutSetConfig) { RET(c, 0); }
HLE(sceAudioOutGetAdopt) { RET(c, 1); }
HLE(sceAudioOutGetRestSample) { RET(c, 0); }
HLE(sceAudiodecInitLibrary) { RET(c, 0); }
HLE(sceAudiodecTermLibrary) { RET(c, 0); }
HLE(sceAudiodecCreateDecoder) { RET(c, 0); }
HLE(sceAudiodecDeleteDecoder) { RET(c, 0); }
HLE(sceAudiodecClearContext) { RET(c, 0); }
HLE(sceAudiodecGetInternalError) { RET(c, 0); }
HLE(sceAudiodecDecode) { RET(c, 0); }

/* NGS (the Vita's audio mixer): a working system with silent voices */
static uint8_t ngs_def[64];
HLE(sceNgsSystemGetRequiredMemorySize) { ST32(ARG(c, 1), 64 * 1024); RET(c, 0); }
HLE(sceNgsSystemInit) { ST32(ARG(c, 3), ARG(c, 0) ? ARG(c, 0) : 0x1000); RET(c, 0); }
HLE(sceNgsSystemRelease) { RET(c, 0); }
HLE(sceNgsSystemUpdate) { RET(c, 0); }
HLE(sceNgsSystemLock) { RET(c, 0); }
HLE(sceNgsSystemUnlock) { RET(c, 0); }
HLE(sceNgsRackGetRequiredMemorySize) { ST32(ARG(c, 2), 64 * 1024); RET(c, 0); }
/* sceNgsRackInit(system, rackBuffer {data, size}, rackDesc, &rack) */
HLE(sceNgsRackInit) {
    uint32_t buf = ARG(c, 1), mem = buf ? LD32(buf) : 0;
    ST32(ARG(c, 3), mem ? mem : gmalloc(64 * 1024));
    RET(c, 0);
}
HLE(sceNgsRackRelease) { RET(c, 0); }
/* voice handles: inside the rack's memory */
HLE(sceNgsRackGetVoiceHandle) { ST32(ARG(c, 2), ARG(c, 0) + 0x100 + 0x40 * (ARG(c, 1) & 0x3ff)); RET(c, 0); }
static uint32_t ngs_def_addr;
static uint32_t def_addr(void) { if (!ngs_def_addr) { ngs_def_addr = rtdata(sizeof ngs_def, 16); } return ngs_def_addr; }
HLE(sceNgsVoiceDefGetMasterBuss) { RET(c, def_addr()); }
HLE_ALIAS(sceNgsVoiceDefGetCompressorBuss, sceNgsVoiceDefGetMasterBuss)
HLE_ALIAS(sceNgsVoiceDefGetEqBuss, sceNgsVoiceDefGetMasterBuss)
HLE_ALIAS(sceNgsVoiceDefGetReverbBuss, sceNgsVoiceDefGetMasterBuss)
HLE_ALIAS(sceNgsVoiceDefGetSimpleAtrac9Voice, sceNgsVoiceDefGetMasterBuss)
HLE_ALIAS(sceNgsVoiceDefGetSimpleVoice, sceNgsVoiceDefGetMasterBuss)
HLE(sceNgsVoiceInit) { RET(c, 0); }
HLE(sceNgsVoicePlay) { RET(c, 0); }
HLE(sceNgsVoiceKeyOff) { RET(c, 0); }
HLE(sceNgsVoiceKill) { RET(c, 0); }
HLE(sceNgsVoicePause) { RET(c, 0); }
HLE(sceNgsVoiceResume) { RET(c, 0); }
HLE(sceNgsVoiceBypassModule) { RET(c, 0); }
HLE(sceNgsVoiceSetModuleCallback) { RET(c, 0); }
HLE(sceNgsVoicePatchSetVolumesMatrix) { RET(c, 0); }
/* sceNgsVoiceLockParams(voice, module, paramsId, &buffer {data, size}): a scratch buffer to write into */
HLE(sceNgsVoiceLockParams) {
    static __thread uint32_t scratch;
    if (!scratch) scratch = rtdata(4096, 16);
    if (ARG(c, 3)) { ST32(ARG(c, 3), scratch); ST32(ARG(c, 3) + 4, 4096); }
    RET(c, 0);
}
HLE(sceNgsVoiceUnlockParams) { RET(c, 0); }
/* SceNgsVoiceInfo: state (bit 0 active? 0 = available), ... */
HLE(sceNgsVoiceGetInfo) { if (ARG(c, 1)) memset(M + ARG(c, 1), 0, 24); RET(c, 0); }
HLE(sceNgsVoiceGetStateData) { if (ARG(c, 2)) memset(M + ARG(c, 2), 0, ARG(c, 3)); RET(c, 0); }
HLE(sceNgsPatchCreateRouting) { if (ARG(c, 1)) ST32(ARG(c, 1), 0x7000 + (vrt_usec() & 0xfff) * 16); RET(c, 0); }
HLE(sceNgsPatchRemoveRouting) { RET(c, 0); }
/* sceNgsPatchGetInfo(patch, routeInfo (24 bytes: outputChannels, inputChannels, 2x2 volume matrix), setup) */
HLE(sceNgsPatchGetInfo) {
    uint32_t r = ARG(c, 1);
    if (r) { memset(M + r, 0, 24); ST32(r, 2); ST32(r + 4, 2); ST32(r + 8, f2u(1.0f)); ST32(r + 20, f2u(1.0f)); }
    RET(c, 0);
}

/* movies (SceAvPlayer): each one has ended as soon as it starts, so the game moves on */
/* AvPlayer: movies aren't decoded yet, so each one "plays" for an instant. The game hears the usual events
   (SceAvPlayerEventReplacement in the init data: object at +40, callback at +44) from a system thread:
   READY once a source is added, then PLAY and STOP when it starts (on its own with autoStart, at +60). */
enum { AVP_STOP = 1, AVP_READY = 2, AVP_PLAY = 3 };
static struct { uint32_t cb, obj; int auto_start; volatile int active; } avp;
static void avp_event(int ev, unsigned delay_us) { if (avp.cb) guest_call_async(avp.cb, avp.obj, (uint32_t)ev, 0, 0, delay_us); }
static void avp_finished(CPU *c) { avp.active = 0; RET(c, 0); }
static void avp_play(void) {
    static uint32_t finished;
    if (!finished) finished = native_address(avp_finished, "avp_finished");
    avp.active = 1;
    avp_event(AVP_PLAY, 1000);
    guest_call_async(finished, 0, 0, 0, 0, 30000);   /* the stream has "ended" */
    avp_event(AVP_STOP, 0);
}
HLE(sceAvPlayerInit) {
    uint32_t d = ARG(c, 0);
    avp.obj = LD32(d + 40); avp.cb = LD32(d + 44); avp.auto_start = M[d + 60] != 0; avp.active = 0;
    rt_log("[movie] player ready (event callback %08x, autoStart %d)", avp.cb, avp.auto_start);
    RET(c, 0x7000);
}
HLE(sceAvPlayerClose) { avp.active = 0; RET(c, 0); }
HLE(sceAvPlayerAddSource) {
    rt_log("[movie] %s: skipped (not decoded yet)", STR(ARG(c, 1)) ? STR(ARG(c, 1)) : "?");
    avp_event(AVP_READY, 1000);
    if (avp.auto_start) avp_play();
    RET(c, 0);
}
HLE(sceAvPlayerStart) { if (!avp.active) avp_play(); RET(c, 0); }
HLE(sceAvPlayerStop) { if (avp.active) { avp.active = 0; avp_event(AVP_STOP, 0); } RET(c, 0); }
HLE(sceAvPlayerPause) { RET(c, 0); }
HLE(sceAvPlayerResume) { RET(c, 0); }
HLE(sceAvPlayerIsActive) { RET(c, avp.active ? 1 : 0); }
HLE(sceAvPlayerGetVideoData) { RET(c, 0); }
HLE(sceAvPlayerGetAudioData) { RET(c, 0); }
HLE(sceAvPlayerSetLooping) { RET(c, 0); }
HLE(sceAvPlayerJumpToTime) { RET(c, 0); }
HLE(sceAvPlayerCurrentTime) { RET64(c, 0); }
HLE(sceAvPlayerStreamCount) { RET(c, 0); }
HLE(sceAvPlayerGetStreamInfo) { RET(c, 0x806a0001); }
HLE(sceAvPlayerEnableStream) { RET(c, 0); }

/* VITA_WATCH=addr,addr,...: logs guest words whose value changed; called once a frame (debugging) */
void vita_watch_words(void) {
    static const char *spec = (const char *)1; static uint32_t addr[32], last[32]; static int n;
    if (spec == (const char *)1) {
        spec = getenv("VITA_WATCH");
        for (const char *p = spec; p && *p && n < 32;) { addr[n] = strtoul(p, (char **)&p, 16); last[n++] = 0xdeadbeef; if (*p == ',') p++; else break; }
    }
    for (int i = 0; i < n; i++) { uint32_t v = LD32(addr[i]); if (v != last[i]) { rt_log("[watch] %08x = %08x", addr[i], v); last[i] = v; } }
}
