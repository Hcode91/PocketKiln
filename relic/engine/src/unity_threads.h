// PocketKiln – threads and signals the way Android's own C library does them, for games that depend on the details
// (Mono's garbage collector stops threads with signals and scans their stacks). Used by the Unity host.
#pragma once
#include "cpu.h"

namespace po {

// Replaces the simple pthread shims of register_pthread, and adds signals.
void register_unity_threads(Runtime &rt);

// A guest thread that runs on the calling host thread (the game's main thread, the sound thread).
class GuestThread {
public:
    GuestThread(Runtime &rt, const char *name, uint32_t stack_size, bool main = false);
    ~GuestThread();
    Cpu &cpu();
    struct State;
private:
    std::shared_ptr<State> st_;
};

// Run handlers of signals that are waiting for this thread. Call after a host call that may have blocked.
void deliver_signals(Cpu &c);
uint32_t guest_tid();  // the calling thread's id, as gettid reports it

}  // namespace po
