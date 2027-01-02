// Stands where Meta's platform library does (lib/arm64-v8a/libovrplatformloader.so) in a converted Quest game. Meta's own
// closes the game when the device has none of Meta's software; a phone hasn't. This one says so instead, and the game goes
// on or stops as it was written to. Every question is answered "Meta isn't available". It never says that the game is
// owned, never gives a user, a purchase or a proof, and must not be made to: those answers are Meta's.
#include <cstdint>
#include <cinttypes>
#include <cstdlib>
#include <deque>
#include <mutex>
#ifdef __ANDROID__
#include <android/log.h>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "KilnVR", __VA_ARGS__)
#else
#include <cstdio>
#define LOG(...) (printf("KilnVR: "), printf(__VA_ARGS__), putchar('\n'))
#endif

#define PUBLIC extern "C" __attribute__((visibility("default")))

namespace {
constexpr uint32_t INITIALIZE = 0x1AD307B4;       // Platform_InitializeAndroidAsynchronous
constexpr int UNABLE_TO_VERIFY = -5;              // ovrPlatformInitialize_UnableToVerify
constexpr const char *WHY = "Meta's software isn't on this device, so nothing can be asked of it. Ownership is not confirmed.";
struct Message { uint64_t request; uint32_t type; };
std::mutex lock;
std::deque<Message *> waiting;
uint64_t last = 0;
// Trace startup only. IDs are local queue numbers. Never log arguments or account data.
constexpr uint64_t TRACE_LIMIT = 32;

uint64_t ask(const char *what, uint32_t type) {
    std::lock_guard<std::mutex> hold(lock);
    waiting.push_back(new Message{++last, type});
    if (last <= TRACE_LIMIT)
        LOG("%s: Meta isn't available, queued error #%" PRIu64 " (%zu pending)", what, last, waiting.size());
    return last;
}
}

// The game is told that starting the platform didn't work: at once where it waits for that, else as a message.
PUBLIC bool ovr_UnityInitWrapper(const char *) { LOG("the platform doesn't start: Meta isn't available"); return false; }
PUBLIC bool ovr_UnityInitWrapperInternal(const char *) { return false; }
PUBLIC bool ovr_UnityInitWrapperStandalone(const char *, void *) { return false; }
#define FAILS(n) PUBLIC int n() { LOG(#n ": Meta isn't available"); return UNABLE_TO_VERIFY; }
FAILS(ovr_PlatformInitializeAndroid) FAILS(ovr_PlatformInitializeAndroidHelper) FAILS(ovr_PlatformInitializeAndroidWithOptions) FAILS(ovr_PlatformInitializeAndroidInHeadlessMode)
FAILS(ovr_PlatformInitializeAndroidInHeadlessModeWithOptions) FAILS(ovr_PlatformInitializePluginAndroid) FAILS(ovr_PlatformInitializePluginAndroidWithOptions) FAILS(ovr_PlatformInitializeUnityAndroid)
FAILS(ovr_PlatformAndroidCheckInitialization)
#define LATER(n) PUBLIC uint64_t n() { return ask(#n, INITIALIZE); }
LATER(ovr_UnityInitWrapperAsynchronous) LATER(ovr_UnityInitWrapperInternalAsynchronous) LATER(ovr_PlatformInitializeAndroidAsynchronous) LATER(ovr_PlatformInitializeAndroidAsynchronousWithOptions)
LATER(ovr_PlatformInitializeUnityAndroidAsynchronous) LATER(ovr_Platform_InitializeStandaloneOculus) LATER(ovr_PlatformInitializeStandaloneAccessToken) LATER(ovr_PlatformInitializeStandaloneAccessTokenWithRequestURI)
PUBLIC int ovr_PlatformInitialize_GetResult(const void *) { return UNABLE_TO_VERIFY; }

// Every question gets a failed answer, in its turn.
#define ASK(n, type) PUBLIC uint64_t n() { return ask(#n, type); }
#include "requests.inc"
PUBLIC Message *ovr_PopMessage() {
    std::lock_guard<std::mutex> hold(lock);
    if (waiting.empty()) return nullptr;
    Message *m = waiting.front();
    waiting.pop_front();
    if (m->request <= TRACE_LIMIT)
        LOG("Game retrieved Meta error #%" PRIu64 " (%zu pending)", m->request, waiting.size());
    return m;
}
PUBLIC void ovr_FreeMessage(Message *m) { delete m; }
PUBLIC uint32_t ovr_Message_GetType(const Message *m) { return m ? m->type : 0; }
PUBLIC uint64_t ovr_Message_GetRequestID(const Message *m) { return m ? m->request : 0; }
PUBLIC bool ovr_Message_IsError(const Message *m) {
    if (m && m->request <= TRACE_LIMIT) LOG("Game checked Meta error #%" PRIu64, m->request);
    return true;
}
PUBLIC const void *ovr_Message_GetError(const Message *m) { return m; }
PUBLIC const void *ovr_Message_GetNativeMessage(const Message *m) { return m; }
PUBLIC int ovr_Error_GetCode(const void *) { return 1; }
PUBLIC int ovr_Error_GetHttpCode(const void *) { return 0; }
PUBLIC const char *ovr_Error_GetMessage(const void *) { return WHY; }
PUBLIC const char *ovr_Error_GetDisplayableMessage(const void *) { return WHY; }

#define TEXT(n) PUBLIC const char *n() { return "Unknown"; }
// zero both as a number and as a fraction, whichever the function gives
#ifdef __aarch64__
#define NOTHING(n) PUBLIC uint64_t n() { register double d asm("d0") = 0; asm volatile("" : : "w"(d)); return 0; }
#else
#define NOTHING(n) PUBLIC uint64_t n() { return 0; }
#endif
#include "names.inc"
