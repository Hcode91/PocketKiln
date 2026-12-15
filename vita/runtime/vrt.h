/* PocketKiln - the PS Vita runtime: shared declarations.
 * A recompiled Vita game (its eboot.elf as C, kiln/src/vita_elf.inc) runs on this: the system libraries it
 * imports (SceLibKernel, SceGxm, SceLibc, ...) are written here as native functions, found by name through
 * the NID table (nids.c). */
#pragma once
#include "cpu.h"
#include "vita_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

/* guest memory map (one flat 4 GB reservation, M) */
#define HEAP_BASE      0x10000000u      /* the C library's malloc */
#define HEAP_LIMIT     0x60000000u
#define BLOCK_BASE     0x60000000u      /* sceKernelAllocMemBlock: memory blocks (user, CDRAM, phycont) */
#define BLOCK_LIMIT    0x80000000u
#define IMAGE_BASE     0x81000000u      /* where a Vita eboot is linked and loaded */
#define BLOCK2_BASE    0x84000000u      /* more memory blocks after the image */
#define BLOCK2_LIMIT   0xC0000000u
#define STACK_BASE     0xC0000000u      /* thread stacks */
#define STACK_LIMIT    0xDF000000u
#define VAR_BASE       0xE0000000u      /* imported variables (fixed by the recompiler) */
#define RTDATA_BASE    0xE1000000u      /* the runtime's own guest-visible data */
#define RTDATA_LIMIT   0xEF000000u
#define NATIVE_BASE    0xF0000000u      /* fake addresses of native functions */

extern const GameTables *G;            /* the loaded game */
extern const VitaModule *VM;

/* Arguments and results: the Vita is hard-float (AAPCS-VFP). Integers in r0-r3 then the stack, a 64-bit
 * value in an even register pair; floats in s0-s15 / doubles in d0-d7, counted separately. */
static inline uint32_t ARG(CPU *c, int i) { return i < 4 ? c->r[i] : LD32(c->r[13] + 4 * (i - 4)); }
static inline uint64_t ARG64(CPU *c, int i) { return ARG(c, i) | (uint64_t)ARG(c, i + 1) << 32; }
static inline float ARGF(CPU *c, int i) { return c->f.s[i]; }
static inline double ARGD(CPU *c, int i) { return c->f.d[i]; }
static inline void RET(CPU *c, uint32_t v) { c->r[0] = v; }
static inline void RET64(CPU *c, uint64_t v) { c->r[0] = (uint32_t)v; c->r[1] = (uint32_t)(v >> 32); }
static inline void RETF(CPU *c, float f) { c->f.s[0] = f; }
static inline void RETD(CPU *c, double d) { c->f.d[0] = d; }
static inline float u2f(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline uint32_t f2u(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

static inline void *PTR(uint32_t a) { return a ? (void *)(M + a) : NULL; }
#define STR(a) ((const char *)PTR(a))
static inline uint32_t GADDR(const void *p) { return p ? (uint32_t)((const uint8_t *)p - M) : 0; }

/* native implementations of imported functions, registered by name (the name in the NID table) */
typedef void (*HleFn)(CPU *c);
void vrt_register(const char *name, HleFn fn);
#define HLE(name) \
    static void hle_##name(CPU *c); \
    __attribute__((constructor)) static void reg_##name(void) { vrt_register(#name, hle_##name); } \
    static void hle_##name(CPU *c)
/* one implementation under several names */
#define HLE_ALIAS(alias, name) \
    __attribute__((constructor)) static void reg_alias_##alias(void) { vrt_register(#alias, hle_##name); }

/* core */
CPU *cpu_new(uint32_t stack_size);          /* a CPU with its own guest stack */
void cpu_free(CPU *c);
void call_guest(CPU *c, uint32_t fn);       /* calls a guest (or native) function, args already set */
uint32_t call_guest4(CPU *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
uint32_t native_address(HleFn fn, const char *name);
void guest_call_async(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, unsigned delay_us);   /* from a system thread */   /* a fake guest address that calls fn */
uint32_t export_value(uint32_t nid);        /* one of the game's exports (0 if none) */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
__attribute__((noreturn)) void rt_fatal(CPU *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *guest_symbol(uint32_t a, uint32_t *off);
extern __thread CPU *current_cpu;
extern int vrt_trace;                       /* VITA_TRACE: log every system call */

/* memory */
uint32_t gmalloc(uint32_t size);
uint32_t gcalloc(uint32_t n, uint32_t size);
uint32_t grealloc(uint32_t p, uint32_t size);
uint32_t gmemalign(uint32_t align, uint32_t size);
void gfree(uint32_t p);
uint32_t gsize(uint32_t p);
uint32_t gstrdup(const char *s);
uint32_t rtdata(uint32_t size, uint32_t align);   /* permanent runtime data the game can see */
uint32_t block_alloc(uint32_t size, uint32_t align);   /* memory block space (freed with block_free) */
void block_free(uint32_t addr);

/* paths: app0: is the game's folder; ux0:/savedata0: go under the save folder */
extern char vrt_game_path[1024];
extern char vrt_save_path[1024];
extern uint32_t vrt_image_end;
void vrt_psarc_each(const char *host, uint64_t max_size, void (*fn)(const uint8_t *data, uint64_t size, void *u), void *u);   /* the end of the loaded eboot (its first segment is at IMAGE_BASE) */
const char *host_path(const char *guest, char *buf, size_t n);

/* kernel objects (UIDs) */
typedef struct KObj KObj;
struct KObj { int type; uint32_t uid; char name[32]; void (*destroy)(KObj *); };
uint32_t kobj_add(KObj *o, int type, const char *name);
KObj *kobj_get(uint32_t uid, int type);
void kobj_del(uint32_t uid);

/* threads: the calling thread's guest UID */
uint32_t vthread_self(void);
void vthread_start_main(uint32_t entry, uint32_t stack_size, uint32_t priority);
void vthread_wait_all(void);

/* time */
uint64_t vrt_usec(void);                    /* microseconds since the runtime started */

/* errors */
#define SCE_OK 0
#define SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID 0x80028000u
#define SCE_KERNEL_ERROR_UNKNOWN_UID       0x80020002u
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT      0x80028005u
#define SCE_KERNEL_ERROR_ERROR             0x80020001u
#define SCE_KERNEL_ERROR_NO_MEMORY         0x80020190u

/* the platform layer (desktop or Android) */
void platform_init(int width, int height);
int platform_frame(void);                   /* presents a frame; returns 0 to quit */
void *platform_gl_proc(const char *name);
int platform_shared_context(void);         /* a GL context sharing the render thread's, current here; 0 if none */
void *platform_window(void);                /* Vulkan: the window to show on (an ANativeWindow), NULL off screen */
void platform_window_size(int *w, int *h);  /* its size in pixels (0 if none) */
double platform_time(void);
void platform_buttons(uint32_t *buttons, uint8_t sticks[4]);   /* Vita pad state (SCE_CTRL_*) */
int platform_touch(int port, int *x, int *y, int max);        /* touches in Vita panel units */
