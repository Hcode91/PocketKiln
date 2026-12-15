/* PocketKiln - runs a recompiled PS Vita game on a desktop (Linux) for testing.
 * usage: vita-run <game.so> <eboot.elf> <game folder> <save folder>
 * Testing switches: VITA_TRACE=1 (every system call), VITA_STRICT=1 (stop at the first missing function),
 * VITA_SECONDS=n (quit after n seconds), VITA_SHOTS=dir (save frames as PPM files), VITA_FRAMES=list. */
#include <stdio.h>
#include <stdlib.h>
int vita_start(const char *game_so, const char *elf, const char *game_dir, const char *save_dir);
int main(int argc, char **argv) {
    if (argc != 5) { fprintf(stderr, "usage: %s <game.so> <eboot.elf> <game folder> <save folder>\n", argv[0]); return 2; }
    return vita_start(argv[1], argv[2], argv[3], argv[4]);
}
