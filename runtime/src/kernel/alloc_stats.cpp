// SPDX-License-Identifier: GPL-3.0-or-later
// [diag] alloc_stats = <ms> (diagnostic, off by default): what the game's heap allocator does in slow frames. The nn::mem::StandardAllocator
// imports (Allocate, Free, Reallocate) are wrapped: each call is counted and timed, then the SDK's own code runs unchanged (the wrapper calls
// the lifted SDK function, as thread_diag.cpp does for nn::os). Every frame of at least <ms> (timed at the frame tick, as the hitch log
// does) gets one `alloc` line: calls by kind, how many of them ran on the thread that ticks frames (not the game's main thread: it reads 0 in the freeze), the time inside them, a histogram of call
// times (many quick calls against a few slow ones), the bytes asked for by size, and the process's page faults over the frame. A line
// every 10 s gives the same for the frames in between, for comparison. Why: the freeze on the frame before a loading screen spends about
// 60% of its main-thread samples in StandardAllocator::Free and CentralHeap::Alloc (desktop, Dec 2 2026, 3 runs); these counts say
// whether a native allocator or committing heap memory ahead would be the fix. The same wrappers carry [memory] small_alloc (below).
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "kernel_internal.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/tl_counts.h"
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

uint64_t original(Kind k) {
    uint64_t a = g_orig[k].load(std::memory_order_relaxed);
    if (!a) {
        a = module_find_symbol(kSyms[k]);
        g_orig[k].store(a, std::memory_order_relaxed);
    }
    return a;
}

// Runs the SDK's own function for `k` on `c` (arguments as the caller left them).
void call_sdk(Kind k, ::Ctx* c) {
    const uint64_t a = original(k);
    if (!a) {   // the wrappers are registered only for imports the SDK defines, so this is not expected
        NXLOG_E("alloc", "%s: no SDK definition to call", kSyms[k]);
        c->x[0] = 0;
        return;
    }
    dispatch_call(c, a);
}

// ---- [memory] small_alloc: a native allocator for the game's small requests ------------------------------------------------------
// Requests of 64 bytes or less (alignment 16 or less) are served from 16/32/48/64-byte slots in runtime memory instead of the SDK's
// lifted heap code: the freeze before a loading screen makes 8-12 million of them in one frame. Each thread keeps its own free lists and
// moves batches to and from one central list per size, so a thread that frees what another allocated does not grow without bound (thread
// caches with batch transfer to a central free list, as in TCMalloc's design: idea only, no code taken). Memory comes from the kernel
// region (alloc_kernel) in 4 MiB chunks, cut into 64 KiB pages of one size each; a page table over that region answers "is this pointer
// ours, and which size" for Free, Reallocate and GetSizeOf. Pointers that are not ours go to the SDK's code unchanged. The slots are
// never given back to the game's heap; [memory] small_alloc_mb caps them (requests past the cap go to the SDK).
constexpr int kClasses = 4;                          // 16, 32, 48, 64 bytes
constexpr uint64_t kSmallPage = 64ull << 10;
constexpr uint64_t kChunk = 4ull << 20;
constexpr uint32_t kBatch = 256;                     // slots moved between a thread and the central list at once
constexpr uint32_t kCacheMax = 2 * kBatch;           // a thread's list longer than this gives a batch back
bool g_small = false;
uint64_t g_small_cap = 0;                            // bytes of pages
uint8_t g_page_cls[mem::kKernelSize / kSmallPage];   // 0: not ours; 1..4: slot size / 16

struct Slot { Slot* next; };
struct Central {
    SRWLOCK lk = SRWLOCK_INIT;
    Slot* head[kClasses] = {};
    uint64_t chunk_next = 0, chunk_end = 0;          // the current chunk, cut into pages
    uint64_t pages_bytes = 0;
} g_central;
struct SmallTag {};
TlCounts<3, SmallTag> g_small_counts;   // 0: served here, 1: freed here, 2: passed to the SDK at the cap (per thread: no shared line per call)
std::atomic<bool> g_small_full{false};   // sticky: the cap is reached or the kernel region gave no chunk (no lock per call after that)

struct Cache {
    Slot* head[kClasses] = {};
    uint32_t n[kClasses] = {};
    uint64_t bump[kClasses] = {}, bump_end[kClasses] = {};
};
thread_local Cache t_cache;

uint64_t slot_bytes(int cls) { return 16ull * (cls + 1); }

bool ours(uint64_t p, int* cls) {
    if (p - mem::kKernelBase >= mem::kKernelSize) return false;
    const uint8_t v = g_page_cls[(p - mem::kKernelBase) / kSmallPage];
    if (!v) return false;
    *cls = v - 1;
    return true;
}

// A new page of size `cls` for this thread's bump range (central lock held by the caller).
bool new_page_locked(int cls, Cache& tc) {
    if (g_central.pages_bytes + kSmallPage > g_small_cap) {
        g_small_full.store(true, std::memory_order_relaxed);
        NXLOG_W("alloc", "[memory] small_alloc: the cap of %llu MiB is reached; small requests go to the SDK from now on",
                    (unsigned long long)(g_small_cap >> 20));
        return false;
    }
    if (g_central.chunk_next == g_central.chunk_end) {
        const uint64_t c = mem::alloc_kernel(kChunk, kSmallPage);
        if (!c) {
            g_small_full.store(true, std::memory_order_relaxed);
            NXLOG_W("alloc", "[memory] small_alloc: the kernel region has no room for more slots; small requests go to the SDK from now on");
            return false;
        }
        g_central.chunk_next = c;
        g_central.chunk_end = c + kChunk;
    }
    const uint64_t pg = g_central.chunk_next;
    g_central.chunk_next += kSmallPage;
    g_central.pages_bytes += kSmallPage;
    g_page_cls[(pg - mem::kKernelBase) / kSmallPage] = static_cast<uint8_t>(cls + 1);
    tc.bump[cls] = pg;
    tc.bump_end[cls] = pg + kSmallPage;
    if ((g_central.pages_bytes & ((64ull << 20) - 1)) == 0)
        NXLOG_I("alloc", "[memory] small_alloc: %llu MiB of slots", (unsigned long long)(g_central.pages_bytes >> 20));   // every 64 MiB
    return true;
}

uint64_t small_alloc(int cls) {
    Cache& tc = t_cache;
    if (Slot* s = tc.head[cls]) {
        tc.head[cls] = s->next;
        tc.n[cls]--;
        return reinterpret_cast<uint64_t>(s);
    }
    if (tc.bump[cls] + slot_bytes(cls) > tc.bump_end[cls]) {
        if (g_small_full.load(std::memory_order_relaxed)) return 0;   // full: the SDK serves it, without the central lock   // 48-byte slots leave 16 bytes unused at the end of a page
        AcquireSRWLockExclusive(&g_central.lk);
        if (Slot* h = g_central.head[cls]) {   // take a batch freed by any thread
            Slot* t = h;
            uint32_t n = 1;
            while (n < kBatch && t->next) {
                t = t->next;
                n++;
            }
            g_central.head[cls] = t->next;
            ReleaseSRWLockExclusive(&g_central.lk);
            t->next = nullptr;
            tc.head[cls] = h->next;
            tc.n[cls] = n - 1;
            return reinterpret_cast<uint64_t>(h);
        }
        const bool ok = new_page_locked(cls, tc);
        ReleaseSRWLockExclusive(&g_central.lk);
        if (!ok) return 0;
    }
    const uint64_t p = tc.bump[cls];
    tc.bump[cls] += slot_bytes(cls);
    return p;
}

void small_free(uint64_t p, int cls) {
    Cache& tc = t_cache;
    Slot* s = reinterpret_cast<Slot*>(p);
    s->next = tc.head[cls];
    tc.head[cls] = s;
    if (++tc.n[cls] <= kCacheMax) return;
    Slot* h = tc.head[cls];   // give the first kBatch back
    Slot* t = h;
    for (uint32_t i = 1; i < kBatch; i++) t = t->next;
    tc.head[cls] = t->next;
    tc.n[cls] -= kBatch;
    AcquireSRWLockExclusive(&g_central.lk);
    t->next = g_central.head[cls];
    g_central.head[cls] = h;
    ReleaseSRWLockExclusive(&g_central.lk);
}

// The size class for a request, or -1 when the SDK should serve it.
int small_class(uint64_t size, uint64_t align) {
    if (size == 0 || size > 64 || align == 0 || align > 16 || (align & (align - 1))) return -1;   // alignment 0: the SDK's answer
    return static_cast<int>((size - 1) >> 4);
}

// True when the request was served here (c->x[0] holds the result).
bool small_try(Kind k, ::Ctx* c) {
    int cls = -1;
    switch (k) {
    case kAlloc:
    case kAllocAligned: {
        cls = small_class(c->x[1], k == kAllocAligned ? c->x[2] : 16);
        if (cls < 0) return false;
        const uint64_t p = small_alloc(cls);
        if (!p) {
            g_small_counts.add(2);
            return false;
        }
        g_small_counts.add(0);
        c->x[0] = p;
        return true;
    }
    case kFree:
        if (!ours(c->x[1], &cls)) return false;
        small_free(c->x[1], cls);
        g_small_counts.add(1);
        return true;
    case kRealloc: {
        const uint64_t p = c->x[1], size = c->x[2];
        if (!ours(p, &cls)) return false;   // not ours (or null): the SDK's Reallocate
        if (size == 0) {                    // as realloc(p, 0): the block is freed
            small_free(p, cls);
            c->x[0] = 0;
            return true;
        }
        if (size <= slot_bytes(cls)) {
            c->x[0] = p;
            return true;
        }
        c->x[1] = size;                     // a larger block from the SDK (x0 is still the allocator), then copy and free ours
        call_sdk(kAlloc, c);
        const uint64_t q = c->x[0];
        if (!q) return true;                // out of memory: p stays valid, as realloc does
        std::memcpy(reinterpret_cast<void*>(q), reinterpret_cast<const void*>(p), slot_bytes(cls));
        small_free(p, cls);
        return true;
    }
    default:
        return false;
    }
}

// StandardAllocator::GetSizeOf(const void*): x0 = this, x1 = ptr.
const char* const kGetSizeOf = "_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv";
std::atomic<uint64_t> g_getsize_orig{0};
void w_getsize(::Ctx* c) {
    int cls = -1;
    if (ours(c->x[1], &cls)) {
        c->x[0] = slot_bytes(cls);
        return;
    }
    uint64_t a = g_getsize_orig.load(std::memory_order_relaxed);
    if (!a) {
        a = module_find_symbol(kGetSizeOf);
        g_getsize_orig.store(a, std::memory_order_relaxed);
    }
    if (!a) {
        c->x[0] = 0;
        return;
    }
    dispatch_call(c, a);
}

bool g_stats = false;

void call_timed(Kind k, ::Ctx* c, uint64_t size, bool sized) {
    if (!g_stats) {
        if (!(g_small && small_try(k, c))) call_sdk(k, c);
        return;
    }
    const uint64_t t0 = qpc();
    if (!(g_small && small_try(k, c))) call_sdk(k, c);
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

// AArch64: x0 = this; Allocate(size[, alignment]) x1 = size, x2 = alignment; Free(ptr) x1 = ptr; Reallocate(ptr, size) x2 = size.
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
            "%s %.1f ms%s%llu frames: %llu calls (alloc %llu, aligned %llu, free %llu, realloc %llu), %llu on the frame-tick thread; "
            "%.2f ms inside (frame-tick thread %.2f ms, longest call %.1f us); call times <1us %llu, <10us %llu, <100us %llu, <1ms %llu, >=1ms %llu; "
            "asked %.1f MiB, sizes <=64 %llu, <=1K %llu, <=64K %llu, <=1M %llu, >1M %llu; page faults %llu",
            what, ms, frames == 1 ? ", " : " over ", (unsigned long long)frames, (unsigned long long)calls,
            (unsigned long long)p.calls[kAlloc], (unsigned long long)p.calls[kAllocAligned], (unsigned long long)p.calls[kFree],
            (unsigned long long)p.calls[kRealloc], (unsigned long long)p.on_presenter, p.ticks * g_tick_us / 1000.0,
            p.ticks_presenter * g_tick_us / 1000.0, p.max_ticks * g_tick_us, (unsigned long long)p.time_bins[0], (unsigned long long)p.time_bins[1],
            (unsigned long long)p.time_bins[2], (unsigned long long)p.time_bins[3], (unsigned long long)p.time_bins[4], p.bytes / 1048576.0,
            (unsigned long long)p.size_bins[0], (unsigned long long)p.size_bins[1], (unsigned long long)p.size_bins[2],
            (unsigned long long)p.size_bins[3], (unsigned long long)p.size_bins[4], (unsigned long long)faults);
}

// [memory] small_alloc: a line every 10 s (requests served, frees, requests passed on at the cap, slot pages).
void small_tick() {
    static uint64_t last = 0;
    const uint64_t now = GetTickCount64();
    if (!last) last = now;
    if (now - last < 10000) return;
    last = now;
    AcquireSRWLockShared(&g_central.lk);
    const uint64_t pages = g_central.pages_bytes;
    ReleaseSRWLockShared(&g_central.lk);
    NXLOG_I("alloc", "small_alloc: %llu served, %llu freed, %llu passed on at the cap; %.1f MiB of slot pages",
            (unsigned long long)g_small_counts.sum(0), (unsigned long long)g_small_counts.sum(1), (unsigned long long)g_small_counts.sum(2),
            pages / 1048576.0);
}

// On the thread that ticks frames, once a frame (diag_frame_tick).
void on_frame() {
    if (g_small) small_tick();
    if (!g_stats) return;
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
    g_stats = g_threshold_ms > 0;
    const int64_t small = config_get_int("memory", "small_alloc", 0);   // 1: on; 2: only the wrappers (to measure their own cost)
    g_small = small == 1;
    const bool wrap_only = small == 2;
    g_small_cap = static_cast<uint64_t>(std::max<int64_t>(16, config_get_int("memory", "small_alloc_mb", 256))) << 20;
    if (!g_stats && !g_small && !wrap_only) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_tick_us = 1e6 / static_cast<double>(f.QuadPart);
    const HleFn fns[kKinds] = {w_alloc, w_alloc_aligned, w_free, w_realloc};
    for (int k = 0; k < kKinds; k++) {
        hle_register(kSyms[k], fns[k]);
        module_override_symbol(kSyms[k]);
    }
    if (g_small) {
        hle_register(kGetSizeOf, w_getsize);
        module_override_symbol(kGetSizeOf);
        NXLOG_I("alloc", "[memory] small_alloc: the game's nn::mem::StandardAllocator requests of 64 bytes or less are served natively (cap %llu MiB)",
                (unsigned long long)(g_small_cap >> 20));
    }
    if (wrap_only) NXLOG_I("alloc", "[memory] small_alloc = 2: the nn::mem::StandardAllocator imports are wrapped, and every call goes to the SDK");
    diag_set_frame_stats_hook(on_frame);
    if (g_stats) {
        NXLOG_I("alloc", "[diag] alloc_stats = %.0f: nn::mem::StandardAllocator calls are counted and timed; frames of %.0f ms or more are logged (tag alloc)",
                g_threshold_ms, g_threshold_ms);
    }
}

}  // namespace nxrt::kernel
