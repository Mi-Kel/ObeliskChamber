// SPDX-License-Identifier: GPL-3.0-or-later
// [memory] release_freed: the pages of large blocks the game frees go back to Windows.
//
// The game takes one block of the heap at boot and runs nn::mem::StandardAllocator over it (claude/Game_Memory_Functions_All); it never
// gives pages back, so every page it has touched stays in the process (the 2-hour soak of 2026-11-28: 5,205 MiB committed from minute 40 to
// the end). Dark Emblem's runtime has commit and decommit hooks for its heap (the names in the SDK headers it ships); this is our own take
// on that idea. The allocator's imports are replaced by thunks that call the SDK's own functions:
//   * Allocate / Reallocate note the start of every block of release_min_kb or more (a counter per 64 KiB of the heap, and a set behind it).
//   * Free of a noted block asks the allocator for the block's size (GetSizeOf, so a note that outlived its block on a path these thunks do
//     not see can do no harm), then, before the SDK's Free runs (the block is still the caller's, nobody else can be handed it yet), resets
//     its pages but release_margin_kb at each end (mem::heap_release_pages): Windows drops them without writing them to the page file, and
//     with release_trim they leave the working set now. The margins keep the allocator's own records at the block's edges intact.
//   * Left alone: memory that meets a memory pool (live, or finalized while the host still holds it: the GPU may read it), a guarded page
//     of the write tracker, or an alias view. Armed pages of the tracker count as written.
// The heap is a section, so the pages stay committed: the commit charge does not change, the RAM in use does. A page the game uses again
// comes back with a soft fault (zeroed or as it was).
//
// Config: [memory] release_freed (env NXRT_MEMORY_RELEASE_FREED), off by default; release_min_kb (4096), release_margin_kb (64),
// release_trim (true). Off, nothing is replaced.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_set>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/write_watch.h"

// From nxrt/nvn_backend.h (gfx/nvn/api_memory.cpp). Declared here so the kernel sources don't need the Vulkan headers that nvn_backend.h
// pulls in.
namespace nxrt::nvn {
bool pool_storage_overlaps(uint64_t lo, uint64_t size);
}

namespace nxrt::kernel {
namespace {

constexpr const char* kTag = "mem.release";
constexpr const char* kAlloc1 = "_ZN2nn3mem17StandardAllocator8AllocateEm";
constexpr const char* kAlloc2 = "_ZN2nn3mem17StandardAllocator8AllocateEmm";
constexpr const char* kRealloc = "_ZN2nn3mem17StandardAllocator10ReallocateEPvm";
constexpr const char* kFree = "_ZN2nn3mem17StandardAllocator4FreeEPv";
constexpr const char* kSizeOf = "_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv";
constexpr uint64_t kGran = 64 * 1024;

// The SDK's own functions, found at their first call (the modules are not loaded yet when the thunks are registered).
struct Sdk {
    const char* name;
    std::atomic<uint64_t> fn{0};
};
Sdk g_alloc1{kAlloc1}, g_alloc2{kAlloc2}, g_realloc{kRealloc}, g_free{kFree}, g_sizeof{kSizeOf};
uint64_t g_min = 4u << 20, g_margin = 64u << 10;
bool g_trim = true;

// How many noted blocks start in each 64 KiB granule of the heap. Free reads it without a lock; only a non-zero count takes the mutex.
std::unique_ptr<std::atomic<uint16_t>[]> g_starts;
uint64_t g_grans = 0;
std::mutex g_mu;
std::unordered_set<uint64_t> g_blocks;

std::atomic<uint64_t> g_noted{0}, g_released{0}, g_released_bytes{0}, g_vetoed{0}, g_small{0};

// The SDK function `fn` with the registers as they are; the caller's return address and crash-report field are kept.
uint64_t call_sdk(::Ctx* c, Sdk& s) {
    uint64_t fn = s.fn.load(std::memory_order_relaxed);
    if (!fn) {
        fn = module_find_symbol(s.name);   // the defining module's address (the override only redirects the imports)
        if (!fn) fn = ~uint64_t{0};        // looked for once: missing
        s.fn.store(fn, std::memory_order_relaxed);
        if (fn == ~uint64_t{0}) NXLOG_E(kTag, "%s: no module defines it; the call answers 0", s.name);
    }
    if (fn == ~uint64_t{0}) {   // as an import nothing defines would behave
        c->x[0] = 0;
        return 0;
    }
    const uint64_t lr = c->x[30], f = c->fn;
    dispatch_call(c, fn);
    c->x[30] = lr;
    c->fn = f;
    return c->x[0];
}

bool granule_of(uint64_t a, uint64_t* g) {
    if (a < mem::kHeapBase) return false;
    const uint64_t i = (a - mem::kHeapBase) / kGran;
    if (i >= g_grans) return false;
    *g = i;
    return true;
}

void note_block(uint64_t ptr) {
    uint64_t g = 0;
    if (!granule_of(ptr, &g)) return;
    std::lock_guard lk(g_mu);
    if (g_blocks.insert(ptr).second) {
        g_starts[g].fetch_add(1, std::memory_order_relaxed);
        g_noted.fetch_add(1, std::memory_order_relaxed);
    }
}

bool take_block(uint64_t ptr) {
    uint64_t g = 0;
    if (!granule_of(ptr, &g) || g_starts[g].load(std::memory_order_relaxed) == 0) return false;
    std::lock_guard lk(g_mu);
    if (!g_blocks.erase(ptr)) return false;
    g_starts[g].fetch_sub(1, std::memory_order_relaxed);
    return true;
}

// Free(self, ptr) is about to run for a noted block.
void release(::Ctx* c, uint64_t self, uint64_t ptr) {
    if (g_sizeof.fn.load(std::memory_order_relaxed) == ~uint64_t{0}) return;
    const uint64_t x0 = c->x[0], x1 = c->x[1];
    c->x[0] = self;
    c->x[1] = ptr;
    const uint64_t size = call_sdk(c, g_sizeof);   // clobbers only what any call may (Free is a call for the game too)
    c->x[0] = x0;
    c->x[1] = x1;
    if (size < g_min || size <= 2 * g_margin) {
        g_small.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t lo = ptr + g_margin, hi = ptr + size - g_margin;
    if (mem::ww::any_guarded(lo, hi) || nvn::pool_storage_overlaps(lo, hi - lo)) {
        if (g_vetoed.fetch_add(1, std::memory_order_relaxed) < 8)
            NXLOG_I(kTag, "block %llx (%llu KiB) left alone: a memory pool or a guarded page is in it", static_cast<unsigned long long>(ptr),
                    static_cast<unsigned long long>(size >> 10));
        return;
    }
    const uint64_t bytes = mem::heap_release_pages(lo, hi - lo, g_trim);
    if (!bytes) return;
    const uint64_t n = g_released.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t total = g_released_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    if (n <= 8 || (n & 63) == 0)
        NXLOG_I(kTag, "freed block %llx: %llu KiB of its pages released; so far %llu blocks / %llu MiB released, %llu left alone, "
                      "%llu noted blocks freed smaller than release_min_kb, %llu noted",
                static_cast<unsigned long long>(ptr), static_cast<unsigned long long>(bytes >> 10), static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(total >> 20), static_cast<unsigned long long>(g_vetoed.load()),
                static_cast<unsigned long long>(g_small.load()), static_cast<unsigned long long>(g_noted.load()));
}

void hle_alloc(::Ctx* c, Sdk& fn) {
    const uint64_t size = c->x[1];
    const uint64_t r = call_sdk(c, fn);
    if (r && size >= g_min) note_block(r);
}
void hle_alloc1(::Ctx* c) { hle_alloc(c, g_alloc1); }   // Allocate(size)
void hle_alloc2(::Ctx* c) { hle_alloc(c, g_alloc2); }   // Allocate(size, alignment)

void hle_realloc(::Ctx* c) {   // Reallocate(ptr, size): the old block is gone either way as far as the notes go (no release: its bytes move)
    const uint64_t old = c->x[1], size = c->x[2];
    if (old) take_block(old);
    const uint64_t r = call_sdk(c, g_realloc);
    if (r && size >= g_min) note_block(r);
}

void hle_free(::Ctx* c) {
    const uint64_t self = c->x[0], ptr = c->x[1];
    if (ptr && take_block(ptr)) release(c, self, ptr);
    call_sdk(c, g_free);
}

}  // namespace

void install_heap_release() {
    if (!config_get_bool("memory", "release_freed", false)) return;
    g_min = static_cast<uint64_t>(std::clamp<int64_t>(config_get_int("memory", "release_min_kb", 4096), 256, int64_t{1} << 24)) << 10;
    g_margin = static_cast<uint64_t>(std::clamp<int64_t>(config_get_int("memory", "release_margin_kb", 64), 4, int64_t{1} << 20)) << 10;
    g_trim = config_get_bool("memory", "release_trim", true);
    g_grans = mem::kHeapMax / kGran;
    g_starts.reset(new std::atomic<uint16_t>[g_grans]());
    hle_register(kAlloc1, hle_alloc1);
    hle_register(kAlloc2, hle_alloc2);
    hle_register(kRealloc, hle_realloc);
    hle_register(kFree, hle_free);
    module_override_symbol(kAlloc1);
    module_override_symbol(kAlloc2);
    module_override_symbol(kRealloc);
    module_override_symbol(kFree);
    NXLOG_I(kTag, "[memory] release_freed: pages of freed blocks of %llu KiB or more go back to Windows (margin %llu KiB, trim %s)",
            static_cast<unsigned long long>(g_min >> 10), static_cast<unsigned long long>(g_margin >> 10), g_trim ? "on" : "off");
}

}  // namespace nxrt::kernel
