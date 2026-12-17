/* Calls Gangstar Vegas (iOS 2.9.0) makes that the runtime lacked: some work as on iOS (CMTime arithmetic,
 * CFDictionary, CGRect, pthreads, SHA-1/SHA-256/HMAC, DES/3DES/AES in CCCrypt), the rest are services an
 * Android player doesn't have (contacts, the keychain's certificates, Bonjour, video decoding, libxml),
 * which answer "not available" the way iOS does when a service is missing, instead of stopping the game. */
#define _GNU_SOURCE
#include "objc.h"
#include <math.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#define IMP(n) void IMP_##n(CPU *c)

uint32_t ns_string_new(const char *s);
uint32_t ns_array(const uint32_t *items, uint32_t n);
static uint32_t S(const char *s) { return objc_sel(s); }
static void say_once(const char *what) {   /* one line per missing service, so a log shows what was asked */
    static const char *seen[256]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == what) return;
    if (n < 256) seen[n++] = what;
    rt_log("[extras] %s: not available here", what);
}
#define UNAVAILABLE(name, value) IMP(name) { say_once(#name); RET(c, (uint32_t)(value)); }

/* ------------------------------------------------------------------ CMTime: {int64 value, int32 timescale, uint32 flags, int64 epoch} */
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
enum { T_VALID = 1, T_ROUNDED = 2, T_POSINF = 4, T_NEGINF = 8, T_INDEF = 16 };
static CMTime time_arg(CPU *c, int i) {   /* a CMTime passed by value: six words from argument i on */
    uint32_t w[6]; for (int k = 0; k < 6; k++) w[k] = ARG(c, i + k);
    CMTime t; memcpy(&t, w, sizeof t); return t;
}
static void time_put(uint32_t out, CMTime t) { if (out) memcpy(M + out, &t, sizeof t); }
static CMTime time_make(int64_t v, int32_t ts) { CMTime t = {v, ts, ts > 0 ? T_VALID : 0, 0}; return t; }
static double time_seconds(CMTime t) {
    if (!(t.flags & T_VALID) || (t.flags & T_INDEF)) return NAN;
    if (t.flags & T_POSINF) return INFINITY;
    if (t.flags & T_NEGINF) return -INFINITY;
    return t.timescale ? (double)t.value / t.timescale : NAN;
}
static CMTime time_from_seconds(double s, int32_t ts) {
    if (isnan(s)) { CMTime t = {0, 0, 0, 0}; return t; }
    if (isinf(s)) { CMTime t = {0, 1, T_VALID | (s > 0 ? T_POSINF : T_NEGINF), 0}; return t; }
    if (ts <= 0) ts = 600;
    return time_make((int64_t)llround(s * ts), ts);
}
static int time_numeric(CMTime t) { return (t.flags & (T_VALID | T_POSINF | T_NEGINF | T_INDEF)) == T_VALID && t.timescale > 0; }
static int32_t ts_of(CMTime a, CMTime b) { return a.timescale > b.timescale ? a.timescale : b.timescale; }
IMP(_CMTimeMake) { time_put(ARG(c, 0), time_make((int64_t)ARG64(c, 1), (int32_t)ARG(c, 3))); }
IMP(_CMTimeMakeWithSeconds) { time_put(ARG(c, 0), time_from_seconds(ARGD(c, 1), (int32_t)ARG(c, 3))); }
IMP(_CMTimeGetSeconds) { RETD(c, time_seconds(time_arg(c, 0))); }
IMP(_CMTimeAdd) {
    CMTime a = time_arg(c, 1), b = time_arg(c, 7);
    if (time_numeric(a) && time_numeric(b) && a.timescale == b.timescale) { a.value += b.value; time_put(ARG(c, 0), a); return; }
    time_put(ARG(c, 0), time_from_seconds(time_seconds(a) + time_seconds(b), ts_of(a, b)));
}
IMP(_CMTimeSubtract) {
    CMTime a = time_arg(c, 1), b = time_arg(c, 7);
    if (time_numeric(a) && time_numeric(b) && a.timescale == b.timescale) { a.value -= b.value; time_put(ARG(c, 0), a); return; }
    time_put(ARG(c, 0), time_from_seconds(time_seconds(a) - time_seconds(b), ts_of(a, b)));
}
IMP(_CMTimeMultiply) {
    CMTime a = time_arg(c, 1); int32_t m = (int32_t)ARG(c, 7);
    if (time_numeric(a)) a.value *= m; else if (a.flags & (T_POSINF | T_NEGINF) && m < 0) a.flags ^= T_POSINF | T_NEGINF;
    time_put(ARG(c, 0), a);
}
static int time_cmp(CMTime a, CMTime b) {   /* invalid < -inf < numbers < +inf < indefinite, as CMTimeCompare orders them */
    int ra = !(a.flags & T_VALID) ? 0 : (a.flags & T_INDEF) ? 4 : (a.flags & T_POSINF) ? 3 : (a.flags & T_NEGINF) ? 1 : 2;
    int rb = !(b.flags & T_VALID) ? 0 : (b.flags & T_INDEF) ? 4 : (b.flags & T_POSINF) ? 3 : (b.flags & T_NEGINF) ? 1 : 2;
    if (ra != rb || ra != 2) return ra < rb ? -1 : ra > rb;
    if (a.timescale == b.timescale) return a.value < b.value ? -1 : a.value > b.value;
    double x = time_seconds(a), y = time_seconds(b);
    return x < y ? -1 : x > y;
}
IMP(_CMTimeCompare) { RET(c, (uint32_t)time_cmp(time_arg(c, 0), time_arg(c, 6))); }
IMP(_CMTimeRangeMake) { time_put(ARG(c, 0), time_arg(c, 1)); time_put(ARG(c, 0) + 24, time_arg(c, 7)); }
IMP(_CMTimeRangeGetEnd) {
    CMTime s = time_arg(c, 1), d = time_arg(c, 7);
    if (time_numeric(s) && time_numeric(d) && s.timescale == d.timescale) { s.value += d.value; time_put(ARG(c, 0), s); return; }
    time_put(ARG(c, 0), time_from_seconds(time_seconds(s) + time_seconds(d), ts_of(s, d)));
}
IMP(_CMTimeRangeContainsTime) {
    CMTime s = time_arg(c, 0), d = time_arg(c, 6), t = time_arg(c, 12);
    double a = time_seconds(s), e = a + time_seconds(d), x = time_seconds(t);
    RET(c, !isnan(x) && x >= a && x < e);
}
IMP(_CMClockGetHostTimeClock) { static uint32_t clock; if (!clock) clock = gcalloc(1, 16); RET(c, clock); }
IMP(_CMTimebaseGetTime) { say_once("CMTimebaseGetTime"); time_put(ARG(c, 0), time_make(0, 0)); }
IMP(_CMSampleBufferGetPresentationTimeStamp) { say_once("CMSampleBufferGetPresentationTimeStamp"); time_put(ARG(c, 0), time_make(0, 0)); }
IMP(_CMSampleBufferGetDuration) { say_once("CMSampleBufferGetDuration"); time_put(ARG(c, 0), time_make(0, 0)); }
IMP(_CMVideoFormatDescriptionGetDimensions) { say_once("CMVideoFormatDescriptionGetDimensions"); RET64(c, 0); }
IMP(_CMVideoFormatDescriptionGetPresentationDimensions) { say_once("CMVideoFormatDescriptionGetPresentationDimensions"); RET64(c, 0); }
/* video decoding and sample buffers (Core Media): nothing is made; errors as when the media can't be read */
#define CM_ERR ((uint32_t)-12780)   /* kCMSampleBufferError_InvalidMediaFormat-style "can't" */
static void out_nil(CPU *c, int i) { if (ARG(c, i)) ST32(ARG(c, i), 0); }
IMP(_CMAudioClockCreate) { say_once("CMAudioClockCreate"); out_nil(c, 1); RET(c, CM_ERR); }
IMP(_CMTimebaseCreateWithMasterClock) { say_once("CMTimebaseCreateWithMasterClock"); out_nil(c, 2); RET(c, CM_ERR); }
IMP(_CMBlockBufferCreateEmpty) { say_once("CMBlockBufferCreateEmpty"); out_nil(c, 3); RET(c, CM_ERR); }
IMP(_CMSampleBufferCreate) { say_once("CMSampleBufferCreate"); out_nil(c, 11); RET(c, CM_ERR); }
IMP(_CMSampleBufferCreateCopyWithNewTiming) { say_once("CMSampleBufferCreateCopyWithNewTiming"); out_nil(c, 4); RET(c, CM_ERR); }
IMP(_CMVideoFormatDescriptionCreateFromH264ParameterSets) { say_once("CMVideoFormatDescriptionCreateFromH264ParameterSets"); out_nil(c, 5); RET(c, CM_ERR); }
IMP(_CMBlockBufferGetDataPointer) { say_once("CMBlockBufferGetDataPointer"); out_nil(c, 2); out_nil(c, 3); out_nil(c, 4); RET(c, CM_ERR); }
UNAVAILABLE(_CMAudioFormatDescriptionGetStreamBasicDescription, 0)
UNAVAILABLE(_CMBlockBufferAppendMemoryBlock, CM_ERR)
UNAVAILABLE(_CMBlockBufferCopyDataBytes, CM_ERR)
UNAVAILABLE(_CMBlockBufferGetDataLength, 0)
UNAVAILABLE(_CMBlockBufferIsRangeContiguous, 0)
UNAVAILABLE(_CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer, CM_ERR)
UNAVAILABLE(_CMSampleBufferGetAudioStreamPacketDescriptionsPtr, CM_ERR)
UNAVAILABLE(_CMSampleBufferGetDataBuffer, 0)
UNAVAILABLE(_CMSampleBufferGetFormatDescription, 0)
UNAVAILABLE(_CMSampleBufferGetImageBuffer, 0)
UNAVAILABLE(_CMSampleBufferGetSampleAttachmentsArray, 0)
UNAVAILABLE(_CMSampleBufferGetSampleTimingInfo, CM_ERR)
UNAVAILABLE(_CMSampleBufferGetSampleTimingInfoArray, CM_ERR)
UNAVAILABLE(_CMSampleBufferInvalidate, CM_ERR)
UNAVAILABLE(_CMTimebaseAddTimerDispatchSource, CM_ERR)
UNAVAILABLE(_CMTimebaseRemoveTimerDispatchSource, CM_ERR)
UNAVAILABLE(_CMTimebaseSetRate, CM_ERR)
UNAVAILABLE(_CMTimebaseSetTime, CM_ERR)
UNAVAILABLE(_CMTimebaseSetTimerDispatchSourceNextFireTime, CM_ERR)
UNAVAILABLE(_CVPixelBufferLockBaseAddress, (uint32_t)-6661)
UNAVAILABLE(_CVPixelBufferUnlockBaseAddress, (uint32_t)-6661)
IMP(_AudioQueueCreateTimeline) { say_once("AudioQueueCreateTimeline"); out_nil(c, 1); RET(c, (uint32_t)-66687); }
UNAVAILABLE(_AudioQueueDisposeTimeline, 0)

/* ------------------------------------------------------------------ CoreFoundation (toll-free: a CFDictionary is an NSDictionary) */
IMP(_CFDictionaryGetValue) { RET(c, ARG(c, 0) ? objc_send(c, ARG(c, 0), S("objectForKey:"), 1, ARG(c, 1)) : 0); }
IMP(_CFDictionaryContainsKey) { RET(c, ARG(c, 0) && objc_send(c, ARG(c, 0), S("objectForKey:"), 1, ARG(c, 1)) != 0); }
IMP(_CFDictionaryGetValueIfPresent) {
    uint32_t v = ARG(c, 0) ? objc_send(c, ARG(c, 0), S("objectForKey:"), 1, ARG(c, 1)) : 0;
    if (v && ARG(c, 2)) ST32(ARG(c, 2), v);
    RET(c, v != 0);
}
IMP(_CFDictionarySetValue) { if (ARG(c, 0) && ARG(c, 1)) objc_send(c, ARG(c, 0), S("setObject:forKey:"), 2, ARG(c, 2), ARG(c, 1)); }
IMP(_CFHash) { RET(c, ARG(c, 0) ? objc_send(c, ARG(c, 0), S("hash"), 0) : 0); }
IMP(_CFAllocatorGetDefault) { RET(c, 0); }
IMP(_CFDataGetTypeID) { RET(c, 20); }   /* as CFGetTypeID answers for NSData */
IMP(_CFStringCreateCopy) { RET(c, ARG(c, 1) ? objc_send(c, ARG(c, 1), S("copy"), 0) : 0); }
IMP(_CFStringConvertEncodingToNSStringEncoding) {
    uint32_t e = ARG(c, 0);
    RET(c, e == 0x08000100 ? 4 : e == 0x0600 ? 1 : e == 0x0201 ? 5 : e == 0x0100 ? 10 : e == 0x0500 ? 12 : e);
}
IMP(_CFStringConvertIANACharSetNameToEncoding) {
    const char *n = ARG(c, 0) ? ns_cstr(ARG(c, 0)) : "";
    RET(c, !strcasecmp(n, "utf-8") || !strcasecmp(n, "utf8") ? 0x08000100 : !strcasecmp(n, "us-ascii") ? 0x0600
         : !strcasecmp(n, "iso-8859-1") || !strcasecmp(n, "latin1") ? 0x0201 : !strcasecmp(n, "windows-1252") ? 0x0500 : 0xffffffffu);
}
IMP(_CFURLCopyPath) { uint32_t s = ARG(c, 0) ? objc_send(c, ARG(c, 0), S("path"), 0) : 0; if (s) obj_retain(s); RET(c, s); }
IMP(_CFURLCopyQueryString) { uint32_t s = ARG(c, 0) ? objc_send(c, ARG(c, 0), S("query"), 0) : 0; if (s) obj_retain(s); RET(c, s); }
IMP(_CFURLCreateStringByReplacingPercentEscapesUsingEncoding) {   /* (alloc, string, leaveEscaped, encoding) */
    const char *s = ARG(c, 1) ? ns_cstr(ARG(c, 1)) : NULL;
    if (!s) { RET(c, 0); return; }
    size_t n = strlen(s); char *o = malloc(n + 1), *p = o;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n + 0 && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char h[3] = {s[i + 1], s[i + 2], 0}; *p++ = (char)strtol(h, NULL, 16); i += 2;
        } else *p++ = s[i];
    }
    *p = 0;
    uint32_t r = ns_string_new(o); free(o); RET(c, r);
}
IMP(_CFUUIDCreateFromUUIDBytes) {   /* (alloc, CFUUIDBytes by value: 16 bytes from argument 1) -- kept as text, as CFUUIDCreate does */
    uint8_t b[16]; for (int k = 0; k < 4; k++) { uint32_t w = ARG(c, 1 + k); memcpy(b + 4 * k, &w, 4); }
    char t[40];
    snprintf(t, sizeof t, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    RET(c, ns_string_new(t));
}
IMP(_CFUUIDGetUUIDBytes) {   /* (out 16 bytes, uuid): from its text */
    uint32_t out = ARG(c, 0); const char *s = ARG(c, 1) ? ns_cstr(ARG(c, 1)) : "";
    uint8_t b[16] = {0}; int k = 0;
    for (const char *p = s; *p && p[1] && k < 16; ) { if (*p == '-') { p++; continue; } char h[3] = {p[0], p[1], 0}; b[k++] = (uint8_t)strtol(h, NULL, 16); p += 2; }
    if (out) memcpy(M + out, b, 16);
}
/* run loops: the runtime's one loop is the main thread's; another thread that "runs" its loop waits until stopped */
static volatile int loop_stopped;
IMP(_CFRunLoopRun) { (void)c; loop_stopped = 0; while (!loop_stopped) usleep(100000); }
IMP(_CFRunLoopStop) { (void)c; loop_stopped = 1; }
IMP(_CFRunLoopWakeUp) { (void)c; }
IMP(_CFRunLoopIsWaiting) { RET(c, 0); }
IMP(_CFRunLoopContainsTimer) { RET(c, 0); }
IMP(_CFRunLoopCopyAllModes) { uint32_t m = ns_string_new("kCFRunLoopDefaultMode"); RET(c, ns_array(&m, 1)); }
IMP(_CFRunLoopPerformBlock) {   /* (loop, mode, block): run on the main thread, as the main queue would */
    extern uint32_t dispatch_main_queue_obj(void); void IMP__dispatch_async(CPU *);
    CPU t = *c; t.r[0] = dispatch_main_queue_obj(); t.r[1] = ARG(c, 2); IMP__dispatch_async(&t);
}
IMP(_CFRunLoopSourceInvalidate) { (void)c; }
IMP(_CFRunLoopTimerInvalidate) { (void)c; }
UNAVAILABLE(_CFRunLoopTimerCreateWithHandler, 0)
IMP(_CFSocketGetSocketFlags) { RET(c, 0); }
/* HTTP messages and Bonjour services (CFNetwork) */
UNAVAILABLE(_CFHTTPMessageAppendBytes, 0)
UNAVAILABLE(_CFHTTPMessageCopyAllHeaderFields, 0)
UNAVAILABLE(_CFHTTPMessageCopyRequestMethod, 0)
UNAVAILABLE(_CFHTTPMessageCopyRequestURL, 0)
UNAVAILABLE(_CFHTTPMessageCopySerializedMessage, 0)
UNAVAILABLE(_CFHTTPMessageCreateEmpty, 0)
UNAVAILABLE(_CFHTTPMessageCreateResponse, 0)
UNAVAILABLE(_CFHTTPMessageIsHeaderComplete, 0)
UNAVAILABLE(_CFHTTPMessageSetHeaderFieldValue, 0)
UNAVAILABLE(_CFNetServiceCreateCopy, 0)
UNAVAILABLE(_CFNetServiceGetTargetHost, 0)
UNAVAILABLE(_CFNetServiceGetType, 0)
IMP(_DNSServiceNATPortMappingCreate) { say_once("DNSServiceNATPortMappingCreate"); out_nil(c, 0); RET(c, (uint32_t)-65563); }   /* kDNSServiceErr_ServiceNotRunning */
UNAVAILABLE(_DNSServiceProcessResult, (uint32_t)-65563)
UNAVAILABLE(_DNSServiceRefDeallocate, 0)
UNAVAILABLE(_DNSServiceRefSockFD, (uint32_t)-1)
UNAVAILABLE(_CNCopyCurrentNetworkInfo, 0)
UNAVAILABLE(_CNCopySupportedInterfaces, 0)
IMP(_SCNetworkReachabilitySetDispatchQueue) { RET(c, 1); }

/* ------------------------------------------------------------------ CoreGraphics: rectangles, colours; paths and gradients draw nothing */
static void rect_put(uint32_t out, float x, float y, float w, float h) { if (!out) return; ST32(out, f2u(x)); ST32(out + 4, f2u(y)); ST32(out + 8, f2u(w)); ST32(out + 12, f2u(h)); }
typedef struct { float x, y, w, h; } R;
static R rect_arg(CPU *c, int i) {   /* standardized: no negative width or height */
    R r = {ARGF(c, i), ARGF(c, i + 1), ARGF(c, i + 2), ARGF(c, i + 3)};
    if (r.w < 0) { r.x += r.w; r.w = -r.w; }
    if (r.h < 0) { r.y += r.h; r.h = -r.h; }
    return r;
}
static int rect_null(R r) { return isinf(r.x) || isinf(r.y); }
IMP(_CGRectIsNull) { RET(c, rect_null(rect_arg(c, 0))); }
IMP(_CGRectEqualToRect) { R a = rect_arg(c, 0), b = rect_arg(c, 4); RET(c, a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h); }
IMP(_CGRectContainsRect) {
    R a = rect_arg(c, 0), b = rect_arg(c, 4);
    RET(c, !rect_null(a) && !rect_null(b) && b.x >= a.x && b.y >= a.y && b.x + b.w <= a.x + a.w && b.y + b.h <= a.y + a.h);
}
IMP(_CGRectIntersectsRect) {
    R a = rect_arg(c, 0), b = rect_arg(c, 4);
    RET(c, !rect_null(a) && !rect_null(b) && a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h);
}
IMP(_CGRectIntersection) {   /* (out, a, b) */
    R a = rect_arg(c, 1), b = rect_arg(c, 5);
    float x0 = fmaxf(a.x, b.x), y0 = fmaxf(a.y, b.y), x1 = fminf(a.x + a.w, b.x + b.w), y1 = fminf(a.y + a.h, b.y + b.h);
    if (rect_null(a) || rect_null(b) || x1 < x0 || y1 < y0) rect_put(ARG(c, 0), INFINITY, INFINITY, 0, 0);
    else rect_put(ARG(c, 0), x0, y0, x1 - x0, y1 - y0);
}
IMP(_CGRectIntegral) {
    R a = rect_arg(c, 1);
    float x0 = floorf(a.x), y0 = floorf(a.y), x1 = ceilf(a.x + a.w), y1 = ceilf(a.y + a.h);
    rect_put(ARG(c, 0), x0, y0, x1 - x0, y1 - y0);
}
IMP(_CGRectApplyAffineTransform) {   /* (out, rect, transform {a,b,c,d,tx,ty}): the box around the turned corners */
    R r = rect_arg(c, 1); float m[6]; for (int k = 0; k < 6; k++) m[k] = ARGF(c, 5 + k);
    float xs[4] = {r.x, r.x + r.w, r.x, r.x + r.w}, ys[4] = {r.y, r.y, r.y + r.h, r.y + r.h};
    float lx = INFINITY, ly = INFINITY, hx = -INFINITY, hy = -INFINITY;
    for (int k = 0; k < 4; k++) {
        float x = m[0] * xs[k] + m[2] * ys[k] + m[4], y = m[1] * xs[k] + m[3] * ys[k] + m[5];
        lx = fminf(lx, x); ly = fminf(ly, y); hx = fmaxf(hx, x); hy = fmaxf(hy, y);
    }
    rect_put(ARG(c, 0), lx, ly, hx - lx, hy - ly);
}
IMP(_CGRectDivide) {   /* (rect, slice *, remainder *, amount, edge): edge 0 minX, 1 minY, 2 maxX, 3 maxY */
    R r = rect_arg(c, 0); uint32_t sl = ARG(c, 4), rem = ARG(c, 5); float a = fmaxf(0, ARGF(c, 6)); int e = (int)ARG(c, 7);
    if (e == 0 || e == 2) { a = fminf(a, r.w);
        if (e == 0) { rect_put(sl, r.x, r.y, a, r.h); rect_put(rem, r.x + a, r.y, r.w - a, r.h); }
        else { rect_put(sl, r.x + r.w - a, r.y, a, r.h); rect_put(rem, r.x, r.y, r.w - a, r.h); }
    } else { a = fminf(a, r.h);
        if (e == 1) { rect_put(sl, r.x, r.y, r.w, a); rect_put(rem, r.x, r.y + a, r.w, r.h - a); }
        else { rect_put(sl, r.x, r.y + r.h - a, r.w, a); rect_put(rem, r.x, r.y, r.w, r.h - a); }
    }
}
IMP(_AVMakeRectWithAspectRatioInsideRect) {   /* (out, size w h, bounding rect) */
    float aw = ARGF(c, 1), ah = ARGF(c, 2); R b = rect_arg(c, 3);
    if (aw <= 0 || ah <= 0) { rect_put(ARG(c, 0), b.x, b.y, 0, 0); return; }
    float s = fminf(b.w / aw, b.h / ah), w = aw * s, h = ah * s;
    rect_put(ARG(c, 0), b.x + (b.w - w) / 2, b.y + (b.h - h) / 2, w, h);
}
IMP(_CGColorGetAlpha) { RETF(c, ARG(c, 0) ? u2f(LD32(ARG(c, 0) + 16)) : 0); }   /* a CGColor is a UIColor: {isa, r, g, b, a} */
IMP(_CGColorGetNumberOfComponents) { RET(c, ARG(c, 0) ? 4 : 0); }
IMP(_CGPathCreateMutable) { RET(c, gcalloc(1, 16)); }
IMP(_CGPathMoveToPoint) { (void)c; }
IMP(_CGPathAddLineToPoint) { (void)c; }
IMP(_CGPathAddArcToPoint) { (void)c; }
IMP(_CGPathAddPath) { (void)c; }
IMP(_CGPathCloseSubpath) { (void)c; }
IMP(_CGContextAddArc) { say_once("CGContextAddArc"); }
IMP(_CGContextAddLines) { say_once("CGContextAddLines"); }
IMP(_CGContextAddPath) { say_once("CGContextAddPath"); }
IMP(_CGContextClip) { say_once("CGContextClip"); }
IMP(_CGContextDrawPath) { say_once("CGContextDrawPath"); }
IMP(_CGContextDrawLinearGradient) { say_once("CGContextDrawLinearGradient"); }
IMP(_CGContextDrawShading) { say_once("CGContextDrawShading"); }
IMP(_CGContextSetLineJoin) { (void)c; }
IMP(_CGContextStrokeRect) { say_once("CGContextStrokeRect"); }
IMP(_CGFunctionCreate) { RET(c, gcalloc(1, 16)); }
IMP(_CGFunctionRelease) { (void)c; }
IMP(_CGGradientCreateWithColors) { RET(c, gcalloc(1, 16)); }
IMP(_CGGradientRelease) { (void)c; }
IMP(_CGGradientCreateWithColorComponents) { RET(c, gcalloc(1, 16)); }   /* (drawn as nothing, like the others) */
/* CFBundleGetVersionNumber: the bundle's version as a number; none here (0, which callers take as unknown) */
IMP(_CFBundleGetVersionNumber) { RET(c, 0); }
/* AudioServicesGetProperty: no such property (kAudioServicesUnsupportedPropertyError, 'pty?') */
IMP(_AudioServicesGetProperty) { RET(c, 0x7074793f); }
IMP(_CGShadingCreateRadial) { RET(c, gcalloc(1, 16)); }
IMP(_CGShadingRelease) { (void)c; }

/* ------------------------------------------------------------------ Foundation functions */
IMP(_NSStringFromCGRect) {
    char t[128]; snprintf(t, sizeof t, "{{%g, %g}, {%g, %g}}", ARGF(c, 0), ARGF(c, 1), ARGF(c, 2), ARGF(c, 3));
    RET(c, ns_string_new(t));
}
IMP(_NSStringFromCGSize) { char t[64]; snprintf(t, sizeof t, "{%g, %g}", ARGF(c, 0), ARGF(c, 1)); RET(c, ns_string_new(t)); }
IMP(_NSRangeFromString) {   /* "{location, length}": the first two numbers */
    const char *s = ARG(c, 0) ? ns_cstr(ARG(c, 0)) : ""; long v[2] = {0, 0}; int k = 0;
    for (const char *p = s; *p && k < 2; ) { if (isdigit((unsigned char)*p)) { v[k++] = strtol(p, (char **)&p, 10); } else p++; }
    RET64(c, (uint32_t)v[0] | (uint64_t)(uint32_t)v[1] << 32);
}
IMP(_NSProtocolFromString) { RET(c, 0); }
IMP(_NSVersionOfLinkTimeLibrary) { RET(c, 0xffffffffu); }
static uint32_t uncaught_handler;
IMP(_NSSetUncaughtExceptionHandler) { uncaught_handler = ARG(c, 0); }
IMP(_NSGetUncaughtExceptionHandler) { RET(c, uncaught_handler); }
IMP(_NSGetSizeAndAlignment) {   /* (type, size *, align *): one type from an @encode string; returns what follows it */
    uint32_t t = ARG(c, 0); if (!t) { RET(c, 0); return; }
    while (M[t] && strchr("rnNoORV", M[t])) t++;
    char ch = (char)M[t]; uint32_t sz = 4;
    switch (ch) { case 'c': case 'C': case 'B': sz = 1; break; case 's': case 'S': sz = 2; break; case 'q': case 'Q': case 'd': sz = 8; break; default: sz = 4; }
    if (ARG(c, 1)) ST32(ARG(c, 1), sz);
    if (ARG(c, 2)) ST32(ARG(c, 2), sz);
    RET(c, M[t] ? t + 1 : t);
}
IMP(__NSDictionaryOfVariableBindings) { RET(c, objc_send(c, objc_class("NSDictionary"), S("dictionary"), 0)); }
IMP(__objc_deallocOnMainThreadHelper) { if (ARG(c, 0)) objc_send(c, ARG(c, 0), S("dealloc"), 0); }
IMP(_UIImageJPEGRepresentation) { say_once("UIImageJPEGRepresentation"); RET(c, 0); }
IMP(_UIImageWriteToSavedPhotosAlbum) { say_once("UIImageWriteToSavedPhotosAlbum"); }
UNAVAILABLE(_UTTypeCopyPreferredTagWithClass, 0)
UNAVAILABLE(_UTTypeCreatePreferredIdentifierForTag, 0)

/* ------------------------------------------------------------------ contacts, certificates, libxml: not here */
IMP(_ABAddressBookCreateWithOptions) { say_once("ABAddressBookCreateWithOptions"); out_nil(c, 1); RET(c, 0); }
IMP(_ABAddressBookGetAuthorizationStatus) { RET(c, 2); }   /* kABAuthorizationStatusDenied */
IMP(_ABAddressBookRequestAccessWithCompletion) {   /* (book, ^(granted, error)): refused */
    uint32_t b = ARG(c, 1);
    if (b) call_guest4(c, LD32(b + 12), b, 0, 0, 0);
}
UNAVAILABLE(_ABMultiValueCopyValueAtIndex, 0)
UNAVAILABLE(_ABMultiValueGetCount, 0)
UNAVAILABLE(_ABRecordCopyValue, 0)
UNAVAILABLE(_SecCertificateCopyData, 0)
UNAVAILABLE(_SecCertificateCopySubjectSummary, 0)
UNAVAILABLE(_SecCertificateCreateWithData, 0)
IMP(_SecTrustEvaluate) { say_once("SecTrustEvaluate"); if (ARG(c, 1)) ST32(ARG(c, 1), 0); RET(c, (uint32_t)-25291); }   /* errSecNotAvailable */
UNAVAILABLE(_SecTrustGetCertificateAtIndex, 0)
UNAVAILABLE(_SecTrustGetCertificateCount, 0)
UNAVAILABLE(_SecTrustSetAnchorCertificates, (uint32_t)-25291)
UNAVAILABLE(_SecTrustSetAnchorCertificatesOnly, (uint32_t)-25291)
UNAVAILABLE(_xmlReadMemory, 0)
IMP(_xmlFree) { (void)c; }
IMP(_xmlFreeDoc) { (void)c; }
IMP(_xmlLastError) { static uint32_t e; if (!e) e = gcalloc(1, 64); RET(c, e); }
UNAVAILABLE(_xmlXPathNewContext, 0)
UNAVAILABLE(_xmlXPathCompile, 0)
UNAVAILABLE(_xmlXPathCompiledEval, 0)
UNAVAILABLE(_xmlXPathRegisterNs, (uint32_t)-1)
IMP(_xmlXPathFreeContext) { (void)c; }
IMP(_xmlXPathFreeObject) { (void)c; }
IMP(_xmlXPathCastToBoolean) { RET(c, 0); }
IMP(_xmlXPathCastToNumber) { RETD(c, NAN); }
IMP(_xmlXPathCastToString) { RET(c, 0); }
UNAVAILABLE(_hash_create, 0)
UNAVAILABLE(_hash_search, 0)

/* ------------------------------------------------------------------ C library and threads */
IMP(_bsearch) {   /* (key, base, n, size, compare) */
    uint32_t key = ARG(c, 0), base = ARG(c, 1), n = ARG(c, 2), sz = ARG(c, 3), cmp = ARG(c, 4);
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2, at = base + mid * sz;
        int r = (int)call_guest4(c, cmp, key, at, 0, 0);
        if (!r) { RET(c, at); return; }
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    RET(c, 0);
}
IMP(_pthread_equal) { RET(c, ARG(c, 0) == ARG(c, 1)); }
IMP(_pthread_detach) { RET(c, 0); }
IMP(_pthread_mach_thread_np) { RET(c, ARG(c, 0)); }
IMP(_pthread_mutexattr_setprotocol) { RET(c, 0); }
static __thread char thread_name[64];
IMP(_pthread_setname_np) {   /* iOS: names the calling thread */
    snprintf(thread_name, sizeof thread_name, "%s", ARG(c, 0) ? STR(ARG(c, 0)) : "");
    char t[16]; snprintf(t, sizeof t, "%s", thread_name); pthread_setname_np(pthread_self(), t);
    RET(c, 0);
}
IMP(_pthread_getname_np) {   /* (thread, buf, len): the calling thread's name */
    uint32_t b = ARG(c, 1), n = ARG(c, 2);
    if (b && n) { size_t l = strlen(thread_name); if (l >= n) l = n - 1; memcpy(M + b, thread_name, l); M[b + l] = 0; }
    RET(c, 0);
}

/* ------------------------------------------------------------------ CommonCrypto: SHA-1, SHA-256, HMAC */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; uint32_t n; } Sha;   /* 108 bytes */
static inline uint32_t rol(uint32_t x, int k) { return x << k | x >> (32 - k); }
static inline uint32_t ror(uint32_t x, int k) { return x >> k | x << (32 - k); }
static void sha1_block(Sha *s, const uint8_t *p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = s->h[0], b = s->h[1], cc = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & cc) | (~b & d); k = 0x5a827999; }
        else if (i < 40) { f = b ^ cc ^ d; k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8f1bbcdc; }
        else { f = b ^ cc ^ d; k = 0xca62c1d6; }
        uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += cc; s->h[3] += d; s->h[4] += e;
}
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
static void sha256_block(Sha *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t v[8]; memcpy(v, s->h, 32);
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25), ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
        uint32_t t1 = v[7] + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        uint32_t t2 = S0 + mj;
        v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1; v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s->h[i] += v[i];
}
static void sha_init(Sha *s, int is256) {
    static const uint32_t i1[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    static const uint32_t i2[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memset(s, 0, sizeof *s);
    if (is256) memcpy(s->h, i2, 32); else memcpy(s->h, i1, 20);
}
static void sha_update(Sha *s, int is256, const uint8_t *p, size_t n) {
    s->len += n;
    while (n) {
        size_t k = 64 - s->n; if (k > n) k = n;
        memcpy(s->buf + s->n, p, k); s->n += (uint32_t)k; p += k; n -= k;
        if (s->n == 64) { if (is256) sha256_block(s, s->buf); else sha1_block(s, s->buf); s->n = 0; }
    }
}
static void sha_final(Sha *s, int is256, uint8_t *out) {
    uint64_t bits = s->len * 8; uint8_t pad = 0x80, z = 0;
    sha_update(s, is256, &pad, 1);
    while (s->n != 56) sha_update(s, is256, &z, 1);
    uint8_t l[8]; for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, is256, l, 8);
    for (int i = 0; i < (is256 ? 8 : 5); i++) { out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16); out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i]; }
}
static void sha(int is256, const uint8_t *p, size_t n, uint8_t *out) { Sha s; sha_init(&s, is256); sha_update(&s, is256, p, n); sha_final(&s, is256, out); }
/* the CC_SHA1_CTX the game holds is 96 bytes: the state is kept there (without the unused upper words of h) */
typedef struct { uint32_t h[5]; uint64_t len; uint8_t buf[64]; uint32_t n; } Sha1Ctx;
static void ctx_load(uint32_t g, Sha *s) { Sha1Ctx t; memcpy(&t, M + g, sizeof t); memset(s, 0, sizeof *s); memcpy(s->h, t.h, 20); s->len = t.len; memcpy(s->buf, t.buf, 64); s->n = t.n; }
static void ctx_store(uint32_t g, const Sha *s) { Sha1Ctx t; memcpy(t.h, s->h, 20); t.len = s->len; memcpy(t.buf, s->buf, 64); t.n = s->n; memcpy(M + g, &t, sizeof t); }
IMP(_CC_SHA1) { uint8_t d[20]; sha(0, PTR(ARG(c, 0)), ARG(c, 1), d); if (ARG(c, 2)) memcpy(M + ARG(c, 2), d, 20); RET(c, ARG(c, 2)); }
IMP(_CC_SHA256) { uint8_t d[32]; sha(1, PTR(ARG(c, 0)), ARG(c, 1), d); if (ARG(c, 2)) memcpy(M + ARG(c, 2), d, 32); RET(c, ARG(c, 2)); }
IMP(_CC_SHA1_Init) { Sha s; sha_init(&s, 0); ctx_store(ARG(c, 0), &s); RET(c, 1); }
IMP(_CC_SHA1_Update) { Sha s; ctx_load(ARG(c, 0), &s); sha_update(&s, 0, PTR(ARG(c, 1)), ARG(c, 2)); ctx_store(ARG(c, 0), &s); RET(c, 1); }
IMP(_CC_SHA1_Final) { Sha s; ctx_load(ARG(c, 1), &s); uint8_t d[20]; sha_final(&s, 0, d); if (ARG(c, 0)) memcpy(M + ARG(c, 0), d, 20); RET(c, 1); }
/* HMAC (kCCHmacAlgSHA1 0, MD5 1, SHA256 2): the CCHmacContext (384 bytes) holds {alg, inner state, outer key pad} */
void md5(const void *p, size_t n, uint8_t out[16]);
typedef struct { uint32_t alg; Sha in; uint8_t opad[64]; uint8_t md5buf_used; } Hmac;
static int hmac_len(uint32_t alg) { return alg == 0 ? 20 : alg == 2 ? 32 : alg == 1 ? 16 : 0; }
static void hmac_init(Hmac *h, uint32_t alg, const uint8_t *key, size_t kl) {
    memset(h, 0, sizeof *h); h->alg = alg;
    uint8_t k[64] = {0}, ip[64];
    if (kl > 64) { if (alg == 2) sha(1, key, kl, k); else sha(0, key, kl, k); } else memcpy(k, key, kl);
    for (int i = 0; i < 64; i++) { ip[i] = k[i] ^ 0x36; h->opad[i] = k[i] ^ 0x5c; }
    sha_init(&h->in, alg == 2); sha_update(&h->in, alg == 2, ip, 64);
}
static void hmac_final(Hmac *h, uint8_t *out) {
    int is256 = h->alg == 2; uint8_t d[32]; sha_final(&h->in, is256, d);
    Sha o; sha_init(&o, is256); sha_update(&o, is256, h->opad, 64); sha_update(&o, is256, d, is256 ? 32 : 20); sha_final(&o, is256, out);
}
IMP(_CCHmac) {   /* (alg, key, keyLength, data, dataLength, macOut) */
    uint32_t alg = ARG(c, 0), out = ARG(c, 5);
    if (alg != 0 && alg != 2) { say_once("CCHmac with an algorithm other than SHA-1 or SHA-256"); if (out) memset(M + out, 0, 64); return; }
    Hmac h; hmac_init(&h, alg, PTR(ARG(c, 1)), ARG(c, 2)); sha_update(&h.in, alg == 2, PTR(ARG(c, 3)), ARG(c, 4));
    uint8_t d[32]; hmac_final(&h, d); if (out) memcpy(M + out, d, (size_t)hmac_len(alg));
}
IMP(_CCHmacInit) {   /* (ctx, alg, key, keyLength) */
    uint32_t alg = ARG(c, 1);
    if (alg != 0 && alg != 2) say_once("CCHmacInit with an algorithm other than SHA-1 or SHA-256");
    Hmac h; hmac_init(&h, alg == 2 ? 2 : 0, PTR(ARG(c, 2)), ARG(c, 3)); memcpy(M + ARG(c, 0), &h, sizeof h);
}
IMP(_CCHmacUpdate) { Hmac h; memcpy(&h, M + ARG(c, 0), sizeof h); sha_update(&h.in, h.alg == 2, PTR(ARG(c, 1)), ARG(c, 2)); memcpy(M + ARG(c, 0), &h, sizeof h); }
IMP(_CCHmacFinal) { Hmac h; memcpy(&h, M + ARG(c, 0), sizeof h); uint8_t d[32]; hmac_final(&h, d); if (ARG(c, 1)) memcpy(M + ARG(c, 1), d, (size_t)hmac_len(h.alg)); }

/* ------------------------------------------------------------------ CommonCrypto: CCCrypt with DES, 3DES and AES (ECB or CBC, PKCS7) */
static const uint8_t IPt[64] = {58,50,42,34,26,18,10,2,60,52,44,36,28,20,12,4,62,54,46,38,30,22,14,6,64,56,48,40,32,24,16,8,
                                57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7};
static const uint8_t FPt[64] = {40,8,48,16,56,24,64,32,39,7,47,15,55,23,63,31,38,6,46,14,54,22,62,30,37,5,45,13,53,21,61,29,
                                36,4,44,12,52,20,60,28,35,3,43,11,51,19,59,27,34,2,42,10,50,18,58,26,33,1,41,9,49,17,57,25};
static const uint8_t Et[48] = {32,1,2,3,4,5,4,5,6,7,8,9,8,9,10,11,12,13,12,13,14,15,16,17,16,17,18,19,20,21,20,21,22,23,24,25,
                               24,25,26,27,28,29,28,29,30,31,32,1};
static const uint8_t Pt[32] = {16,7,20,21,29,12,28,17,1,15,23,26,5,18,31,10,2,8,24,14,32,27,3,9,19,13,30,6,22,11,4,25};
static const uint8_t PC1[56] = {57,49,41,33,25,17,9,1,58,50,42,34,26,18,10,2,59,51,43,35,27,19,11,3,60,52,44,36,
                                63,55,47,39,31,23,15,7,62,54,46,38,30,22,14,6,61,53,45,37,29,21,13,5,28,20,12,4};
static const uint8_t PC2[48] = {14,17,11,24,1,5,3,28,15,6,21,10,23,19,12,4,26,8,16,7,27,20,13,2,
                                41,52,31,37,47,55,30,40,51,45,33,48,44,49,39,56,34,53,46,42,50,36,29,32};
static const uint8_t SH[16] = {1,1,2,2,2,2,2,2,1,2,2,2,2,2,2,1};
static const uint8_t SB[8][64] = {
    {14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13},
    {15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9},
    {10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12},
    {7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14},
    {2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3},
    {12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13},
    {4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12},
    {13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11}};
static uint64_t perm(uint64_t in, const uint8_t *t, int n, int inbits) {
    uint64_t o = 0; for (int i = 0; i < n; i++) o = o << 1 | (in >> (inbits - t[i]) & 1); return o;
}
static void des_keys(const uint8_t *k, uint64_t sub[16]) {
    uint64_t key = 0; for (int i = 0; i < 8; i++) key = key << 8 | k[i];
    uint64_t cd = perm(key, PC1, 56, 64); uint32_t C = (uint32_t)(cd >> 28) & 0xfffffff, D = (uint32_t)cd & 0xfffffff;
    for (int r = 0; r < 16; r++) {
        for (int s = 0; s < SH[r]; s++) { C = ((C << 1) | (C >> 27)) & 0xfffffff; D = ((D << 1) | (D >> 27)) & 0xfffffff; }
        sub[r] = perm((uint64_t)C << 28 | D, PC2, 48, 56);
    }
}
static uint64_t des_block(uint64_t b, const uint64_t sub[16], int decrypt) {
    b = perm(b, IPt, 64, 64);
    uint32_t L = (uint32_t)(b >> 32), Rr = (uint32_t)b;
    for (int r = 0; r < 16; r++) {
        uint64_t e = perm(Rr, Et, 48, 32) ^ sub[decrypt ? 15 - r : r]; uint32_t f = 0;
        for (int s = 0; s < 8; s++) { int six = (int)(e >> (42 - 6 * s)) & 63; f = f << 4 | SB[s][(six & 32) | ((six & 1) << 4) | ((six >> 1) & 15)]; }
        f = (uint32_t)perm(f, Pt, 32, 32);
        uint32_t t = L ^ f; L = Rr; Rr = t;
    }
    return perm((uint64_t)Rr << 32 | L, FPt, 64, 64);
}
/* AES: the S-box is worked out (multiplicative inverse, then the affine step), not typed in */
static uint8_t aes_s[256], aes_si[256];
static uint8_t gmul(uint8_t a, uint8_t b) { uint8_t p = 0; while (b) { if (b & 1) p ^= a; a = (uint8_t)(a << 1 ^ (a & 0x80 ? 0x1b : 0)); b >>= 1; } return p; }
static void aes_tables(void) {
    if (aes_s[0]) return;
    for (int x = 0; x < 256; x++) {
        uint8_t inv = 0; if (x) for (int y = 1; y < 256; y++) if (gmul((uint8_t)x, (uint8_t)y) == 1) { inv = (uint8_t)y; break; }
        uint8_t s = inv; for (int k = 1; k < 5; k++) s ^= (uint8_t)(inv << k | inv >> (8 - k));
        s ^= 0x63; aes_s[x] = s; aes_si[s] = (uint8_t)x;
    }
}
typedef struct { int nr; uint8_t rk[240]; } Aes;
static int aes_key(Aes *a, const uint8_t *k, int kl) {
    if (kl != 16 && kl != 24 && kl != 32) return 0;
    aes_tables();
    int nk = kl / 4; a->nr = nk + 6; memcpy(a->rk, k, (size_t)kl);
    uint8_t rcon = 1;
    for (int i = nk; i < 4 * (a->nr + 1); i++) {
        uint8_t t[4]; memcpy(t, a->rk + 4 * (i - 1), 4);
        if (i % nk == 0) { uint8_t u = t[0]; t[0] = aes_s[t[1]] ^ rcon; t[1] = aes_s[t[2]]; t[2] = aes_s[t[3]]; t[3] = aes_s[u]; rcon = gmul(rcon, 2); }
        else if (nk > 6 && i % nk == 4) for (int j = 0; j < 4; j++) t[j] = aes_s[t[j]];
        for (int j = 0; j < 4; j++) a->rk[4 * i + j] = a->rk[4 * (i - nk) + j] ^ t[j];
    }
    return 1;
}
static void aes_block(const Aes *a, uint8_t *s, int decrypt) {
    #define ARK(r) for (int j = 0; j < 16; j++) s[j] ^= a->rk[16 * (r) + j]
    uint8_t t[16];
    if (!decrypt) {
        ARK(0);
        for (int r = 1; r <= a->nr; r++) {
            for (int j = 0; j < 16; j++) s[j] = aes_s[s[j]];
            for (int j = 0; j < 16; j++) t[j] = s[(j + 4 * (j % 4)) % 16];   /* ShiftRows: row j%4 moves left by j%4 */
            memcpy(s, t, 16);
            if (r != a->nr) for (int col = 0; col < 4; col++) {
                uint8_t *p = s + 4 * col, a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                p[0] = gmul(a0, 2) ^ gmul(a1, 3) ^ a2 ^ a3; p[1] = a0 ^ gmul(a1, 2) ^ gmul(a2, 3) ^ a3;
                p[2] = a0 ^ a1 ^ gmul(a2, 2) ^ gmul(a3, 3); p[3] = gmul(a0, 3) ^ a1 ^ a2 ^ gmul(a3, 2);
            }
            ARK(r);
        }
    } else {
        ARK(a->nr);
        for (int r = a->nr - 1; r >= 0; r--) {
            for (int j = 0; j < 16; j++) t[(j + 4 * (j % 4)) % 16] = s[j];
            for (int j = 0; j < 16; j++) s[j] = aes_si[t[j]];
            ARK(r);
            if (r) for (int col = 0; col < 4; col++) {
                uint8_t *p = s + 4 * col, a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                p[0] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9); p[1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
                p[2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11); p[3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
            }
        }
    }
    #undef ARK
}
enum { kCCSuccess = 0, kCCParamError = -4300, kCCBufferTooSmall = -4301, kCCAlignmentError = -4303, kCCDecodeError = -4304, kCCUnimplemented = -4305 };
typedef struct { int alg; uint64_t ks[3][16]; Aes aes; } Cipher;
static int cipher_key(Cipher *k, int alg, const uint8_t *key, size_t kl) {
    k->alg = alg;
    if (alg == 0) return aes_key(&k->aes, key, (int)kl);
    if (alg == 1) { if (kl != 8) return 0; des_keys(key, k->ks[0]); return 1; }
    if (alg == 2) { if (kl != 24) return 0; for (int i = 0; i < 3; i++) des_keys(key + 8 * i, k->ks[i]); return 1; }
    return 0;
}
static void cipher_block(const Cipher *k, uint8_t *b, int decrypt) {
    if (k->alg == 0) { aes_block(&k->aes, b, decrypt); return; }
    uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | b[i];
    if (k->alg == 1) v = des_block(v, k->ks[0], decrypt);
    else if (!decrypt) v = des_block(des_block(des_block(v, k->ks[0], 0), k->ks[1], 1), k->ks[2], 0);
    else v = des_block(des_block(des_block(v, k->ks[2], 1), k->ks[1], 0), k->ks[0], 1);
    for (int i = 7; i >= 0; i--) { b[i] = (uint8_t)v; v >>= 8; }
}
/* the whole of a message, as CCCrypt does it; returns a status and the length written */
static int crypt_all(int op, int alg, uint32_t opts, const uint8_t *key, size_t kl, const uint8_t *iv, const uint8_t *in, size_t n,
                     uint8_t *out, size_t avail, size_t *moved) {
    Cipher k; *moved = 0;
    if ((op != 0 && op != 1) || !cipher_key(&k, alg, key, kl)) return alg > 2 ? kCCUnimplemented : kCCParamError;
    size_t bs = alg == 0 ? 16 : 8; int pad = opts & 1, ecb = opts & 2;
    uint8_t chain[16] = {0}; if (iv && !ecb) memcpy(chain, iv, bs);
    if (op == 0) {
        size_t total = pad ? (n / bs + 1) * bs : n;
        if (!pad && n % bs) return kCCAlignmentError;
        if (total > avail) { *moved = total; return kCCBufferTooSmall; }
        for (size_t o = 0; o < total; o += bs) {
            uint8_t b[16];
            for (size_t i = 0; i < bs; i++) b[i] = o + i < n ? in[o + i] : (uint8_t)(total - n);
            if (!ecb) for (size_t i = 0; i < bs; i++) b[i] ^= chain[i];
            cipher_block(&k, b, 0);
            memcpy(out + o, b, bs); memcpy(chain, b, bs);
        }
        *moved = total; return kCCSuccess;
    }
    if (n % bs) return kCCAlignmentError;
    if (n > avail) { *moved = n; return kCCBufferTooSmall; }
    for (size_t o = 0; o < n; o += bs) {
        uint8_t b[16], c0[16]; memcpy(b, in + o, bs); memcpy(c0, b, bs);
        cipher_block(&k, b, 1);
        if (!ecb) for (size_t i = 0; i < bs; i++) b[i] ^= chain[i];
        memcpy(out + o, b, bs); memcpy(chain, c0, bs);
    }
    size_t len = n;
    if (pad && n) {
        uint8_t p = out[n - 1];
        if (!p || p > bs) return kCCDecodeError;
        for (size_t i = 0; i < p; i++) if (out[n - 1 - i] != p) return kCCDecodeError;
        len -= p;
    }
    *moved = len; return kCCSuccess;
}
IMP(_CCCrypt) {   /* (op, alg, options, key, keyLength, iv, dataIn, dataInLength, dataOut, dataOutAvailable, dataOutMoved *) */
    size_t moved = 0;
    int r = crypt_all((int)ARG(c, 0), (int)ARG(c, 1), ARG(c, 2), PTR(ARG(c, 3)), ARG(c, 4), PTR(ARG(c, 5)),
                      PTR(ARG(c, 6)), ARG(c, 7), PTR(ARG(c, 8)), ARG(c, 9), &moved);
    if (r == kCCUnimplemented) say_once("CCCrypt with an algorithm other than AES, DES or 3DES");
    if (ARG(c, 10)) ST32(ARG(c, 10), (uint32_t)moved);
    RET(c, (uint32_t)r);
}
/* the step-by-step CCCryptor: not here (a game that needs it gets kCCUnimplemented, as for an unknown algorithm) */
IMP(_CCCryptorCreate) { say_once("CCCryptorCreate"); if (ARG(c, 6)) ST32(ARG(c, 6), 0); RET(c, (uint32_t)kCCUnimplemented); }
IMP(_CCCryptorUpdate) { if (ARG(c, 5)) ST32(ARG(c, 5), 0); RET(c, (uint32_t)kCCUnimplemented); }
IMP(_CCCryptorFinal) { if (ARG(c, 3)) ST32(ARG(c, 3), 0); RET(c, (uint32_t)kCCUnimplemented); }
IMP(_CCCryptorGetOutputLength) { RET(c, ARG(c, 1) + 32); }
IMP(_CCCryptorRelease) { RET(c, 0); }

#ifdef EXTRAS_SELFTEST   /* cc -DEXTRAS_SELFTEST: checks against published test vectors */
int extras_selftest(void) {
    int bad = 0; uint8_t d[32], o[64]; size_t m;
    sha(0, (const uint8_t *)"abc", 3, d);
    bad |= memcmp(d, "\xa9\x99\x3e\x36\x47\x06\x81\x6a\xba\x3e\x25\x71\x78\x50\xc2\x6c\x9c\xd0\xd8\x9d", 20) != 0;
    sha(1, (const uint8_t *)"abc", 3, d);
    bad |= (memcmp(d, "\xba\x78\x16\xbf\x8f\x01\xcf\xea\x41\x41\x40\xde\x5d\xae\x22\x23\xb0\x03\x61\xa3\x96\x17\x7a\x9c\xb4\x10\xff\x61\xf2\x00\x15\xad", 32) != 0) << 1;
    const uint8_t dk[8] = {0x13, 0x34, 0x57, 0x79, 0x9b, 0xbc, 0xdf, 0xf1}, dp[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    crypt_all(0, 1, 2, dk, 8, NULL, dp, 8, o, 64, &m);
    bad |= (memcmp(o, "\x85\xe8\x13\x54\x0f\x0a\xb4\x05", 8) != 0) << 2;
    uint8_t ak[16], ap[16]; for (int i = 0; i < 16; i++) { ak[i] = (uint8_t)i; ap[i] = (uint8_t)(i * 0x11); }
    crypt_all(0, 0, 2, ak, 16, NULL, ap, 16, o, 64, &m);
    bad |= (memcmp(o, "\x69\xc4\xe0\xd8\x6a\x7b\x04\x30\xd8\xcd\xb7\x80\x70\xb4\xc5\x5a", 16) != 0) << 3;
    uint8_t back[64]; crypt_all(1, 0, 2, ak, 16, NULL, o, 16, back, 64, &m);
    bad |= (memcmp(back, ap, 16) != 0) << 4;
    crypt_all(0, 0, 1, ak, 16, ak, (const uint8_t *)"hello", 5, o, 64, &m); size_t m2;
    crypt_all(1, 0, 1, ak, 16, ak, o, m, back, 64, &m2);
    bad |= (m2 != 5 || memcmp(back, "hello", 5)) << 5;
    return bad;
}
#endif

/* ------------------------------------------------------------------ iOS 3 games (N.O.V.A.): a few more imports */
IMP(_CFArrayRemoveAllValues) { if (ARG(c, 0)) objc_send(c, ARG(c, 0), objc_sel("removeAllObjects"), 0); }
/* NSNumber here holds an int (at +4); the CFNumber types it's read as */
IMP(_CFNumberGetValue) {
    uint32_t n = ARG(c, 0), type = ARG(c, 1), out = ARG(c, 2);
    if (!n || !out) { RET(c, 0); return; }
    int32_t v = (int32_t)LD32(n + 4);
    switch (type) {
    case 1: case 7: ST8(out, (uint32_t)v); break;                          /* SInt8, Char */
    case 2: case 8: ST16(out, (uint32_t)v); break;                         /* SInt16, Short */
    case 4: case 11: ST32(out, (uint32_t)v); ST32(out + 4, v < 0 ? 0xFFFFFFFFu : 0); break;   /* SInt64, LongLong */
    case 5: case 12: case 16: ST32(out, f2u((float)v)); break;             /* Float32, Float, CGFloat */
    case 6: case 13: { double d = v; uint64_t u; memcpy(&u, &d, 8); ST32(out, (uint32_t)u); ST32(out + 4, (uint32_t)(u >> 32)); break; }
    default: ST32(out, (uint32_t)v); break;                                /* SInt32, Int, Long, CFIndex, NSInteger */
    }
    RET(c, 1);
}
/* CGAffineTransformConcat(t1, t2): t1 then t2; the result through the hidden pointer, the transforms' floats after it */
IMP(_CGAffineTransformConcat) {
    float a[6], b[6];
    for (int i = 0; i < 6; i++) { a[i] = ARGF(c, 1 + i); b[i] = ARGF(c, 7 + i); }
    float r[6] = {a[0] * b[0] + a[1] * b[2], a[0] * b[1] + a[1] * b[3], a[2] * b[0] + a[3] * b[2], a[2] * b[1] + a[3] * b[3],
                  a[4] * b[0] + a[5] * b[2] + b[4], a[4] * b[1] + a[5] * b[3] + b[5]};
    for (int i = 0; i < 6; i++) ST32(c->r[0] + 4 * i, f2u(r[i]));
}
/* thread cancellation: games use it to stop their own worker threads at exit; nothing is cancelled here */
IMP(_pthread_cancel) { RET(c, 0); }
IMP(_pthread_setcanceltype) { if (ARG(c, 1)) ST32(ARG(c, 1), 0); RET(c, 0); }
IMP(_pthread_testcancel) { (void)c; }
/* struct protoent { char *p_name; char **p_aliases; int p_proto; } for tcp and udp */
IMP(_getprotobyname) {
    static uint32_t tcp, udp;
    const char *n = STR(ARG(c, 0));
    if (!tcp) {
        tcp = gcalloc(1, 16); ST32(tcp, gstrdup("tcp")); ST32(tcp + 4, tcp + 12); ST32(tcp + 8, 6);
        udp = gcalloc(1, 16); ST32(udp, gstrdup("udp")); ST32(udp + 4, udp + 12); ST32(udp + 8, 17);
    }
    RET(c, n && !strcmp(n, "tcp") ? tcp : n && !strcmp(n, "udp") ? udp : 0);
}
/* realpath$DARWIN_EXTSN: the path as given, made absolute (guest paths are already canonical here) */
IMP(_realpath_DARWIN_EXTSN) {
    const char *p = STR(ARG(c, 0));
    uint32_t out = ARG(c, 1);
    if (!p) { RET(c, 0); return; }
    if (!out) out = gmalloc(1024);
    size_t n = strlen(p);
    if (n > 1023) n = 1023;
    memcpy(M + out, p, n);
    M[out + n] = 0;
    RET(c, out);
}
