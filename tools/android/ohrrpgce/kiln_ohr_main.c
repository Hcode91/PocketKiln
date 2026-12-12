/*
 * PocketKiln's entry point for the OHRRPGCE player (replacing the engine's android/sdlmain.c). SDL2's Android glue
 * calls SDL_main with the arguments OhrGameActivity gives: the game's save folder, then the .rpg file.
 *
 * The engine keeps its settings, saves and logs under the folder it starts in (on Android it takes that as its app
 * folder), so it starts in the game's own save folder: that keeps each game's saves apart and lets PocketKiln back
 * them up like any other game's.
 */
#include <stdio.h>
#include <unistd.h>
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

int SDL_main(int argc, char **argv) {
    if (argc < 3) {
        __android_log_print(ANDROID_LOG_ERROR, "PocketKiln", "OHRRPGCE: needs the save folder and the .rpg file");
        return 1;
    }
    if (chdir(argv[1]) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, "PocketKiln", "OHRRPGCE: can't open the save folder %s", argv[1]);
        return 1;
    }
    /* the engine sees: its name, then the .rpg (and any further arguments) */
    argv[1] = argv[0];
    return main(argc - 1, argv + 1);
}
