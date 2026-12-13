/*
 * PocketKiln's entry point for the OHRRPGCE player (replacing the engine's android/sdlmain.c). SDL2's Android glue
 * calls SDL_main with the arguments OhrGameActivity gives: the game's save folder, then the .rpg file.
 *
 * The engine keeps its settings, saves and logs under the folder it starts in (on Android it takes that as its app
 * folder), so it starts in the game's own save folder: that keeps each game's saves apart and lets PocketKiln back
 * them up like any other game's.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unwind.h>
#include <android/log.h>

int main(int argc, char **argv);
void fb_hRtInit(void);

/* FreeBASIC's runtime must be set up before the engine's own module constructors run (they use it as soon as the
 * library loads). On Android its start-up is a plain constructor, so its place among the library's constructors
 * depends on link order, and here it came last: the engine's constructors then ran on an uninitialised runtime and
 * the game hung while loading. This one runs first (priority 101); the runtime's own call later finds it already
 * set up and does nothing. */
__attribute__((constructor(101))) static void kiln_fb_runtime_first(void) {
    fb_hRtInit();
}

/* ---- where the engine's thread is, 10 and 30 seconds after it starts ----
 * If the engine stops responding without crashing (no log, no crash report), the log still shows where it is: a
 * watchdog thread signals the engine's thread, which logs its own call stack (each frame as library + offset, so it
 * can be matched against the build). Harmless if the game is running normally: it just shows the main loop. */
static pid_t engine_tid;

static _Unwind_Reason_Code kiln_frame(struct _Unwind_Context *ctx, void *arg) {
    int *n = (int *)arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (!pc || (*n)++ >= 40) return _URC_END_OF_STACK;
    Dl_info info;
    if (dladdr((void *)pc, &info) && info.dli_fname) {
        const char *lib = strrchr(info.dli_fname, '/');
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "  #%02d %s+0x%lx %s", *n - 1, lib ? lib + 1 : info.dli_fname,
                            (unsigned long)(pc - (uintptr_t)info.dli_fbase), info.dli_sname ? info.dli_sname : "");
    } else {
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "  #%02d pc %p", *n - 1, (void *)pc);
    }
    return _URC_NO_REASON;
}

static void kiln_where(int sig) {
    (void)sig;
    int n = 0;
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "OHRRPGCE engine thread is at:");
    _Unwind_Backtrace(kiln_frame, &n);
}

static void *kiln_watchdog(void *arg) {
    (void)arg;
    const int when[] = { 10, 20 };   /* seconds to wait before each look */
    for (int i = 0; i < 2; i++) {
        sleep(when[i]);
        syscall(SYS_tgkill, getpid(), engine_tid, SIGUSR2);
    }
    return NULL;
}

static void kiln_start_watchdog(void) {
    engine_tid = (pid_t)syscall(SYS_gettid);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = kiln_where;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR2, &sa, NULL);
    pthread_t t;
    if (pthread_create(&t, NULL, kiln_watchdog, NULL) == 0) pthread_detach(t);
}

int SDL_main(int argc, char **argv) {
    if (argc < 3) {
        __android_log_print(ANDROID_LOG_ERROR, "PocketKiln", "OHRRPGCE: needs the save folder and the .rpg file");
        return 1;
    }
    if (chdir(argv[1]) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, "PocketKiln", "OHRRPGCE: can't open the save folder %s", argv[1]);
        return 1;
    }
    kiln_start_watchdog();
    /* the engine sees: its name, then the .rpg (and any further arguments) */
    argv[1] = argv[0];
    return main(argc - 1, argv + 1);
}
