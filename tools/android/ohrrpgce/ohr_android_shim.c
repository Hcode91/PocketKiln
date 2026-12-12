/* Stand-ins for the calls the OHRRPGCE engine makes into its old SDL 1.2 Android port (on-screen keyboard and
   buttons, OUYA store, emailing files). PocketKiln runs the engine on SDL2 and draws its own touch controls, so
   these do nothing. FreeBASIC "integer" is 64-bit on arm64. */
#include <stdint.h>
typedef intptr_t fbint;
void SDL_ANDROID_SetScreenKeyboardShown(fbint shown) { (void)shown; }
fbint SDL_ANDROID_ToggleScreenKeyboardWithoutTextInput(void) { return 0; }
int SDL_ANDROID_IsScreenKeyboardShown(void) { return 0; }
int SDL_ANDROID_IsRunningOnConsole(void) { return 0; }
int SDL_ANDROID_IsRunningOnOUYA(void) { return 0; }
void SDL_ANDROID_set_java_gamepad_keymap(fbint a, fbint b, fbint c, fbint x, fbint y, fbint z, fbint l1, fbint r1,
                                         fbint l2, fbint r2, fbint lt, fbint rt) {}
void SDL_ANDROID_set_ouya_gamepad_keymap(fbint p, fbint u, fbint r, fbint l, fbint d, fbint o, fbint a, fbint uu,
                                         fbint y, fbint l1, fbint r1, fbint l2, fbint r2, fbint lt, fbint rt) {}
fbint SDL_ANDROID_SetScreenKeyboardButtonKey(fbint id, fbint key) { return 0; }
fbint SDL_ANDROID_SetScreenKeyboardButtonDisable(fbint id, int disable) { return 0; }
void SDL_ANDROID_SetOUYADeveloperId(const char *id) {}
void SDL_ANDROID_OUYAPurchaseRequest(const char *ident, const char *key, fbint size) {}
int SDL_ANDROID_OUYAPurchaseIsReady(void) { return 1; }
int SDL_ANDROID_OUYAPurchaseSucceeded(void) { return 0; }
void SDL_ANDROID_OUYAReceiptsRequest(const char *key, fbint size) {}
int SDL_ANDROID_OUYAReceiptsAreReady(void) { return 1; }
const char *SDL_ANDROID_OUYAReceiptsResult(void) { return ""; }
fbint SDL_ANDROID_EmailFiles(const char *to, const char *subject, const char *msg, const char *f1, const char *f2,
                             const char *f3) { return 0; }
