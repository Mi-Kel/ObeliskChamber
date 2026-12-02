// SPDX-License-Identifier: GPL-3.0-or-later
// [diag] alloc_stats = <ms> (diagnostic, off by default): what the game's heap allocator does in slow frames. The nn::mem::StandardAllocator
// imports (Allocate, Free, Reallocate) are wrapped: each call is counted and timed, then the SDK's own code runs unchanged (the wrapper calls
// the lifted SDK function, as thread_diag.cpp does for nn::os). Every frame of at least <ms> (timed at the frame tick, as the hitch log
// does) gets one `alloc` line: calls by kind, how many of them ran on the presenting thread, the time inside them, a histogram of call
// times (many quick calls against a few slow ones), the bytes asked for by size, and the process's page faults over the frame. A line
// every 10 s gives the same for the frames in between, for comparison. Why: the freeze on the frame before a loading screen spends about
// 60% of its main-thread samples in StandardAllocator::Free and CentralHeap::Alloc (desktop, Dec 2 2026, 3 runs); these counts say
// whether a native allocator or committing heap memory ahead would be the fix.
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

#include "kernel_internal.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/module.h"

namespace nxrt::kernel {
namespace {

enum Kind { kAlloc, kAllocAligned, kFree, kRealloc, kKinds };
constexpr const char* kSyms[kKinds] = {
    "_ZN2nn3mem17StandardAllocator8AllocateEm",
    "_ZN2nn3mem17StandardAllocator8AllocateEmm",
    "_ZN2nn3mem17StandardAllocator4FreeEPv",
    "_ZN2nn3mem17StandardAllocator10ReallocateEPvm",
};
constexpr int kTimeBins = 5;   // call time < 1 us, < 10 us, < 100 us, < 1 ms, >= 1 ms
constexpr int kSizeBins = 5;   // bytes asked <= 64, <= 1 KiB, <= 64 KiB, <= 1 MiB, larger

struct Counts {
    std::atomic<uint64_t> calls[kKinds] = {};
    std::atomic<uint64_t> on_presenter = {};   // calls on the thread that presents (the game's main thread)
    std::atomic<uint64_t> ticks = {};          // QPC ticks inside the calls, all threads
    std::atomic<uint64_t> ticks_presenter = {};
    std::atomic<uint64_t> max_ticks = {};
    std::atomic<uint64_t> time_bins[kTimeBins] = {};
    std::atomic<uint64_t> size_bins[kSizeBins] = {};
    std::atomic<uint64_t> bytes = {};
};

Counts g_frame;        // since the last frame tick
Counts g_window;       // the frames under the threshold since the last 10 s line
std::atomic<uint64_t> g_orig[kKinds] = {};
double g_threshold_ms = 0;
double g_tick_us = 0;  // microseconds per QPC tick
thread_local bool t_presenter = false;

uint64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<uint64_t>(t.QuadPart);
}

void bump(std::atomic<uint64_t>& a, uint64_t v) { a.fetch_add(v, std::memory_order_relaxed); }

int size_bin(uint64_t n) { return n <= 64 ? 0 : n <= 1024 ? 1 : n <= (64u << 10) ? 2 : n <= (1u << 20) ? 3 : 4; }

void call_timed(Kind k, ::Ctx* c, uint64_t size, bool sized) {
    uint64_t a = g_orig[k].load(std::memory_order_relaxed);
    if (!a) {
        a = module_find_symbol(kSyms[k]);
        g_orig[k].store(a, std::memory_order_relaxed);
    }
    if (!a) {   // overridden only when the SDK defines it (install), so this is not expected
        NXLOG_E("alloc", "%s: no SDK definition to call", kSyms[k]);
        c->x[0] = 0;
        return;
    }
    const uint64_t t0 = qpc();
    dispatch_call(c, a);
    const uint64_t dt = qpc() - t0;
    Counts& f = g_frame;
    bump(f.calls[k], 1);
    bump(f.ticks, dt);
    if (t_presenter) {
        bump(f.on_presenter, 1);
        bump(f.ticks_presenter, dt);
    }
    uint64_t m = f.max_ticks.load(std::memory_order_relaxed);
    while (dt > m && !f.max_ticks.compare_exchange_weak(m, dt, std::memory_order_relaxed)) {}
    const double us = dt * g_tick_us;
    bump(f.time_bins[us < 1 ? 0 : us < 10 ? 1 : us < 100 ? 2 : us < 1000 ? 3 : 4], 1);
    if (sized) {
        bump(f.size_bins[size_bin(size)], 1);
        bump(f.bytes, size);
    }
}

// AArch64: x0 = this; Allocate(size[, alignment]) x1 = size; Free(ptr) x1 = ptr; Reallocate(ptr, size) x2 = size.
void w_alloc(::Ctx* c) { call_timed(kAlloc, c, c->x[1], true); }
void w_alloc_aligned(::Ctx* c) { call_timed(kAllocAligned, c, c->x[1], true); }
void w_free(::Ctx* c) { call_timed(kFree, c, 0, false); }
void w_realloc(::Ctx* c) { call_timed(kRealloc, c, c->x[2], true); }

uint64_t take(std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); }

// Moves the frame's counts into `to` (when not null) and returns them in plain numbers.
struct Plain {
    uint64_t calls[kKinds], on_presenter, ticks, ticks_presenter, max_ticks, time_bins[kTimeBins], size_bins[kSizeBins], bytes;
};
Plain drain(Counts& from) {
    Plain p{};
    for (int i = 0; i < kKinds; i++) p.calls[i] = take(from.calls[i]);
    p.on_presenter = take(from.on_presenter);
    p.ticks = take(from.ticks);
    p.ticks_presenter = take(from.ticks_presenter);
    p.max_ticks = take(from.max_ticks);
    for (int i = 0; i < kTimeBins; i++) p.time_bins[i] = take(from.time_bins[i]);
    for (int i = 0; i < kSizeBins; i++) p.size_bins[i] = take(from.size_bins[i]);
    p.bytes = take(from.bytes);
    return p;
}
void add_to(Counts& to, const Plain& p) {
    for (int i = 0; i < kKinds; i++) bump(to.calls[i], p.calls[i]);
    bump(to.on_presenter, p.on_presenter);
    bump(to.ticks, p.ticks);
    bump(to.ticks_presenter, p.ticks_presenter);
    uint64_t m = to.max_ticks.load(std::memory_order_relaxed);
    if (p.max_ticks > m) to.max_ticks.store(p.max_ticks, std::memory_order_relaxed);   // only the frame hook writes the window
    for (int i = 0; i < kTimeBins; i++) bump(to.time_bins[i], p.time_bins[i]);
    for (int i = 0; i < kSizeBins; i++) bump(to.size_bins[i], p.size_bins[i]);
    bump(to.bytes, p.bytes);
}

uint64_t page_faults() {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof pmc;
    return GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc) ? pmc.PageFaultCount : 0;
}

void log_line(const char* what, const Plain& p, double ms, uint64_t frames, uint64_t faults) {
    const uint64_t calls = p.calls[kAlloc] + p.calls[kAllocAligned] + p.calls[kFree] + p.calls[kRealloc];
    NXLOG_I("alloc",
            "%s %.1f ms%s%llu frames: %llu calls (alloc %llu, aligned %llu, free %llu, realloc %llu), %llu on the presenting thread; "
            "%.2f ms inside (presenting thread %.2f ms, longest call %.1f us); call times <1us %llu, <10us %llu, <100us %llu, <1ms %llu, >=1ms %llu; "
            "asked %.1f MiB, sizes <=64 %llu, <=1K %llu, <=64K %llu, <=1M %llu, >1M %llu; page faults %llu",
            what, ms, frames == 1 ? ", " : " over ", (unsigned long long)frames, (unsigned long long)calls,
            (unsigned long long)p.calls[kAlloc], (unsigned long long)p.calls[kAllocAligned], (unsigned long long)p.calls[kFree],
            (unsigned long long)p.calls[kRealloc], (unsigned long long)p.on_presenter, p.ticks * g_tick_us / 1000.0,
            p.ticks_presenter * g_tick_us / 1000.0, p.max_ticks * g_tick_us, (unsigned long long)p.time_bins[0], (unsigned long long)p.time_bins[1],
            (unsigned long long)p.time_bins[2], (unsigned long long)p.time_bins[3], (unsigned long long)p.time_bins[4], p.bytes / 1048576.0,
            (unsigned long long)p.size_bins[0], (unsigned long long)p.size_bins[1], (unsigned long long)p.size_bins[2],
            (unsigned long long)p.size_bins[3], (unsigned long long)p.size_bins[4], (unsigned long long)faults);
}

// On the presenting thread, once a frame (diag_frame_tick).
void on_frame() {
    static uint64_t last = 0, win_start = 0, win_frames = 0, last_faults = 0, win_faults = 0;
    static uint32_t lines = 0;
    t_presenter = true;
    const uint64_t now = qpc(), faults = page_faults();
    if (!last) {
        last = win_start = now;
        last_faults = faults;
        drain(g_frame);
        return;
    }
    const double ms = (now - last) * g_tick_us / 1000.0;
    const uint64_t df = faults - last_faults;
    last = now;
    last_faults = faults;
    const Plain p = drain(g_frame);
    if (ms >= g_threshold_ms) {
        if (lines < 2000) {   // a bound on the log for a run that is slow throughout
            lines++;
            log_line("slow frame", p, ms, 1, df);
        }
    } else {
        add_to(g_window, p);
        win_frames++;
        win_faults += df;
    }
    const double win_ms = (now - win_start) * g_tick_us / 1000.0;
    if (win_ms >= 10000.0) {
        if (win_frames) log_line("other frames", drain(g_window), win_ms, win_frames, win_faults);
        else drain(g_window);
        win_start = now;
        win_frames = 0;
        win_faults = 0;
    }
}

}  // namespace

void install_alloc_stats() {
    g_threshold_ms = static_cast<double>(config_get_int("diag", "alloc_stats", 0));
    if (g_threshold_ms <= 0) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_tick_us = 1e6 / static_cast<double>(f.QuadPart);
    const HleFn fns[kKinds] = {w_alloc, w_alloc_aligned, w_free, w_realloc};
    for (int k = 0; k < kKinds; k++) {
        hle_register(kSyms[k], fns[k]);
        module_override_symbol(kSyms[k]);
    }
    diag_set_frame_stats_hook(on_frame);
    NXLOG_I("alloc", "[diag] alloc_stats = %.0f: nn::mem::StandardAllocator calls are counted and timed; frames of %.0f ms or more are logged (tag alloc)",
            g_threshold_ms, g_threshold_ms);
}

}  // namespace nxrt::kernel
