// SPDX-License-Identifier: GPL-3.0-or-later
// Native routines that the lifted game code calls in place of a lifted guest function (GameConfig.inline_replace bodies; see
// recomp/games/fefw/config.py). Linked into fefw.exe with the lifted libraries (tools/build/fefw_build.py), so no runtime change is
// needed. Each one keeps the guest function's results exactly or hands the call back to the lifted original (`orig`).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>
#include <nxrecomp/ctx.h>
#include "zstd.h"

namespace {

// FEFW_HLE_ZSTD=0 turns the native zstd decoder off (every call goes to the lifted original).
int zstd_enabled() {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_ZSTD");
        v = !(e && e[0] == '0');
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

}  // namespace

// The game's zstd (1.5.x, statically linked in main): ZSTD_decompressMultiFrame(dctx, dst, dstCapacity, src, srcSize, dict, dictSize,
// ddict), which ZSTD_decompressStream's single-pass shortcut and the one-shot API call when whole frames are in memory (the loading /
// area-change hot path: 50-75 % of some loading frames). Decoding is defined by the format, so any conforming decoder writes the same
// bytes and returns the same size. Without a dictionary the guest dctx contributes only parameters that make a frame fail (window
// limit, magicless format, checksum policy), and its internal tables are reset before the next frame: a native error therefore
// re-runs the call in the lifted original, and so does any call with a dictionary. The registers the call leaves are x0 = the size;
// x19-x29 and SP are untouched (callee-saved), the rest are free under the AAPCS64.
// The guest dctx fields read (this build's layout, as the lifted ZSTD_decompressMultiFrame / ZSTD_decompressStream use them): the
// frame format at +0x7598 (0 = ZSTD_f_zstd1, with magic) and maxWindowSize at +0x7638 (the default, 2^27 + 1): with anything else
// set, the call stays with the original, so a window limit or format the native decoder does not share cannot change a result.
extern "C" void nx_hle_zstd_multiframe(Ctx* c, void (*orig)(Ctx*)) {
    const uint64_t dctx = c->x[0];
    if (!zstd_enabled() || c->x[5] || c->x[6] || c->x[7] || rd32(dctx + 0x7598) != 0 || rd64(dctx + 0x7638) != (1ull << 27) + 1) {
        orig(c);
        return;
    }
    static thread_local ZSTD_DCtx* d = nullptr;
    if (!d && !(d = ZSTD_createDCtx())) {
        orig(c);
        return;
    }
    const size_t r = ZSTD_decompressDCtx(d, reinterpret_cast<void*>(c->x[1]), static_cast<size_t>(c->x[2]),
                                         reinterpret_cast<const void*>(c->x[3]), static_cast<size_t>(c->x[4]));
    if (ZSTD_isError(r)) {
        orig(c);
        return;
    }
    c->x[0] = r;
}

// ---- Culling tests ---------------------------------------------------------------------------------------------------------------------
// Two leaf functions of main that the main thread calls for every object against every culling volume (2.6 % and 3.5 % of its time in the
// profile of 2026-11-14): "does this box touch the view volume" and "does this box touch this cylinder". Both read their two arguments,
// write nothing and return 0 or 1 in w0, so a native version only has to give the same answer. These are our own C++ for what the
// game's functions compute, with the operations in the game's order: every product, sum and comparison below is one the original
// makes, in single precision, with no multiply and add fused that the original kept apart (the pragma) and a fused one where it has
// FMLA (cull_fma, which follows the lifted code's own choice for the build: recomp fpexact.h nx_fmaf). A NaN can only reach a
// comparison here, and a comparison's answer does not depend on which NaN it is, so the lifted code's NaN bit patterns play no part.
// Checked with recomp/tests/hle_cull_test.cpp against the lifted functions: 3 million random cases each (random bytes, NaN, infinities,
// empty and inverted boxes, every plane count and flag among them), no answer differing, in each of the three ways the game code is
// built (FMA3; without it with NX_FAST_FMA; without it with the exact library fmaf).
//
// FEFW_HLE_CULL (environment): unset or 1 = the native tests (default), 0 = the lifted originals, 2 = both, compared: the lifted
// answer is the one returned, and cull_verify.log beside the program gets the first 16 calls that differ and a count line at the
// first call and at each power of four after it. On by default since fefw-recomp turned on this code of ours (their #217, metrist38),
// whose test also looks for the value at which each answer changes (recomp/tests/hle_cull_test.cpp).
#pragma clang fp contract(off)

namespace {

typedef float __attribute__((may_alias)) cf32;
typedef int32_t __attribute__((may_alias)) ci32;

inline float cull_fma(float a, float b, float c) {
#if defined(__FMA__)
    return __builtin_fmaf(a, b, c);
#elif defined(NX_FAST_FMA)
    return a * b + c;                  // two roundings, as the lifted code of this build
#else
    return fmaf(a, b, c);
#endif
}
inline float cull_sqrt(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }

// A box as the callers pass it: minimum at +0, maximum at +0x10 (x, y, z).
struct CullBox { const cf32 *mn, *mx; };
inline CullBox cull_box(uint64_t a) { return {reinterpret_cast<const cf32*>(a), reinterpret_cast<const cf32*>(a + 0x10)}; }

// View volume: its own bounds at +0x10 / +0x20, planes of 0x20 bytes from +0x30 (normal x, y, z, a fourth float multiplied by 0;
// distance at +0x10 of the entry), plane count at +0xf0, "use the bounds" at +0xf4, and at +0x100 bit 0 a flag that leaves plane 3 out.
// A plane's side: dot(normal, the box corner least far along the normal) + distance, summed as (z + x) + (w + y) like the original,
// whose four lanes these are (the corner's fourth lane is 0).
inline bool view_plane_out(const cf32* p, __m128 mn, __m128 mx) {
    const __m128 n = _mm_loadu_ps(p);
    const __m128 ge = _mm_cmpge_ps(n, _mm_setzero_ps());                     // false for a negative or NaN component: the maximum
    const __m128 prod = _mm_mul_ps(n, _mm_or_ps(_mm_and_ps(ge, mn), _mm_andnot_ps(ge, mx)));
    const __m128 s = _mm_add_ps(prod, _mm_movehl_ps(prod, prod));            // (x + z, y + w)
    const float side = (_mm_cvtss_f32(s) + _mm_cvtss_f32(_mm_shuffle_ps(s, s, 1))) + p[4];
    return side > 0.0f;
}

int cull_view_box(uint64_t v, uint64_t box) {
    const CullBox b = cull_box(box);
    const cf32 *lo = reinterpret_cast<const cf32*>(v + 0x10), *hi = reinterpret_cast<const cf32*>(v + 0x20);
    if (*reinterpret_cast<const ci32*>(v + 0xf4)) {
        if (lo[0] > b.mx[0] || b.mn[0] > hi[0] || lo[1] > b.mx[1] || b.mn[1] > hi[1] || lo[2] > b.mx[2] || b.mn[2] > hi[2]) return 0;
    }
    const int n = *reinterpret_cast<const ci32*>(v + 0xf0);
    if (n < 1) return 1;
    const __m128 xyz = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));       // the corner's fourth lane is 0
    const __m128 mn = _mm_and_ps(_mm_loadu_ps(b.mn), xyz), mx = _mm_and_ps(_mm_loadu_ps(b.mx), xyz);
    const cf32* plane = reinterpret_cast<const cf32*>(v + 0x30);
    const bool skip3 = *reinterpret_cast<const uint8_t*>(v + 0x100) & 1;
    for (int i = 0; i < n; ++i) {
        if (skip3 && i == 3) continue;
        if (view_plane_out(plane + 8 * i, mn, mx)) return 0;
    }
    return 1;
}

// Cylinder volume (a thick ray): a frame of four columns at +0x10 (only its x and y rows are used), two end planes at +0x70 and +0x80
// (x, y, z, d) used when bit 0 of +0xb0 is set, six box corner numbers at +0x94 (bit 0 = maximum x, bit 1 = maximum y, bit 2 =
// maximum z: the box's outline seen along the axis, in order), the radius at +0xac.
inline int cull_edge_near_origin(float ax, float ay, float bx, float by, float radius) {
    const float ex = bx - ax, ey = by - ay;
    const float nx = 0.0f - ax, ny = 0.0f - ay;
    const float t = nx * ex + ny * ey;
    float cx, cy;
    if (t <= 0.0f) {
        cx = ax, cy = ay;
    } else {
        const float len2 = ex * ex + ey * ey;
        if (t >= len2) {
            cx = bx, cy = by;
        } else {
            const float f = t / len2;
            cx = ex * f + ax, cy = ey * f + ay;
        }
    }
    return cull_sqrt(cx * cx + cy * cy) <= radius;
}

int cull_cylinder_box(uint64_t v, uint64_t box) {
    const CullBox b = cull_box(box);
    if (*reinterpret_cast<const uint8_t*>(v + 0xb0) & 1) {
        for (int i = 0; i < 2; ++i) {
            const cf32* p = reinterpret_cast<const cf32*>(v + 0x70 + 0x10 * static_cast<uint64_t>(i));
            const float vx = !(p[0] >= 0.0f) ? b.mx[0] : b.mn[0];
            const float vy = !(p[1] >= 0.0f) ? b.mx[1] : b.mn[1];
            const float vz = !(p[2] >= 0.0f) ? b.mx[2] : b.mn[2];
            const float px = p[0] * vx, py = p[1] * vy, pz = p[2] * vz, pw = p[3] * 1.0f;
            if ((pz + px) + (pw + py) > 0.0f) return 0;
        }
    }
    const cf32* m = reinterpret_cast<const cf32*>(v + 0x10);          // m[4 * column + row]
    const ci32* corner = reinterpret_cast<const ci32*>(v + 0x94);
    float px[6], py[6];
    for (int j = 0; j < 6; ++j) {
        const int c = corner[j];
        const float cx = (c & 1) ? b.mx[0] : b.mn[0], cy = (c & 2) ? b.mx[1] : b.mn[1], cz = (c & 4) ? b.mx[2] : b.mn[2];
        px[j] = m[12] + cull_fma(m[8], cz, cull_fma(m[4], cy, m[0] * cx));
        py[j] = m[13] + cull_fma(m[9], cz, cull_fma(m[5], cy, m[1] * cx));
    }
    const float kEps = 1.1920929e-07f;
    int k = -1;
    for (int j = 0; j < 5; ++j) {
        const float dx = px[5] - px[j], dy = py[5] - py[j];
        if (!(dx * dx + dy * dy <= kEps)) {
            k = j;
            break;
        }
    }
    const float radius = *reinterpret_cast<const cf32*>(v + 0xac);
    int first_ccw = 1, from = 5, to = 5;
    if (k >= 0) {
        const float ax = px[5], ay = py[5], bx = px[k], by = py[k];
        if (cull_edge_near_origin(ax, ay, bx, by, radius)) return 1;
        const float ex = bx - ax, ey = by - ay;
        const float s = ((0.0f - ay) * ex) * 1.0f + ((0.0f - ax) * ey) * -1.0f;
        first_ccw = s >= 0.0f;
        from = k;
        to = k + 1;
    }
    int inside = 1;
    for (; to != 6; ++to) {
        const float ax = px[from], ay = py[from], bx = px[to], by = py[to];
        const float dx = ax - bx, dy = ay - by;
        if (dx * dx + dy * dy <= kEps) continue;
        if (cull_edge_near_origin(ax, ay, bx, by, radius)) return 1;
        if (inside) {
            const float ex = bx - ax, ey = by - ay;
            const float s = (ex * (0.0f - ay)) * 1.0f + (ey * (0.0f - ax)) * -1.0f;
            inside = first_ccw ^ !(s >= 0.0f);
        }
        from = to;
    }
    return inside;
}

int cull_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_CULL");
        v = e && e[0] >= '0' && e[0] <= '2' && !e[1] ? e[0] - '0' : 1;
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
    }
    return v;
}

// FEFW_HLE_CULL=2: the lifted function has run and left its answer in w0; `mine` is the native one for the same arguments.
void cull_verify(const char* name, int which, int mine, uint64_t vol, uint64_t box, const Ctx* c) {
    static uint64_t calls[2], differ[2];
    const uint64_t n = __atomic_add_fetch(&calls[which], 1, __ATOMIC_RELAXED);
    const int theirs = static_cast<int>(static_cast<uint32_t>(c->x[0]));
    uint64_t d = __atomic_load_n(&differ[which], __ATOMIC_RELAXED);
    const bool bad = theirs != mine;
    if (bad) d = __atomic_add_fetch(&differ[which], 1, __ATOMIC_RELAXED);
    const bool count_line = (n & (n - 1)) == 0 && (__builtin_ctzll(n) & 1) == 0;     // 1, 4, 16, 64, ...
    if (!(bad && d <= 16) && !count_line) return;
    FILE* f = fopen("cull_verify.log", "a");
    if (!f) return;
    if (bad && d <= 16) {
        fprintf(f, "%s: call %llu differs: lifted %d, native %d; volume", name, static_cast<unsigned long long>(n), theirs, mine);
        for (int i = 0; i < 0x108; i += 4) fprintf(f, " %08x", rd32(vol + static_cast<uint64_t>(i)));
        fprintf(f, "; box");
        for (int i = 0; i < 0x20; i += 4) fprintf(f, " %08x", rd32(box + static_cast<uint64_t>(i)));
        fprintf(f, "\n");
    }
    if (count_line) fprintf(f, "%s: %llu calls compared, %llu differ\n", name, static_cast<unsigned long long>(n), static_cast<unsigned long long>(d));
    fclose(f);
}

}  // namespace

extern "C" void nx_hle_cull_view_box(Ctx* c, void (*orig)(Ctx*)) {
    const int mode = cull_mode();
    if (mode == 0) {
        orig(c);
        return;
    }
    const uint64_t vol = c->x[0], box = c->x[1];
    const int r = cull_view_box(vol, box);
    if (mode == 2) {
        orig(c);
        cull_verify("view volume / box", 0, r, vol, box, c);
        return;
    }
    c->x[0] = static_cast<uint32_t>(r);
}

extern "C" void nx_hle_cull_cylinder_box(Ctx* c, void (*orig)(Ctx*)) {
    const int mode = cull_mode();
    if (mode == 0) {
        orig(c);
        return;
    }
    const uint64_t vol = c->x[0], box = c->x[1];
    const int r = cull_cylinder_box(vol, box);
    if (mode == 2) {
        orig(c);
        cull_verify("cylinder / box", 1, r, vol, box, c);
        return;
    }
    c->x[0] = static_cast<uint32_t>(r);
}

// For the test program (recomp/tests): the two tests by their arguments.
extern "C" int nx_hle_cull_view_box_raw(uint64_t volume, uint64_t box) { return cull_view_box(volume, box); }
extern "C" int nx_hle_cull_cylinder_box_raw(uint64_t volume, uint64_t box) { return cull_cylinder_box(volume, box); }

// ---- Small allocations: nn::mem::StandardAllocator ----------------------------------------------------------------------------------------
// The SDK's StandardAllocator::Allocate / Free / Reallocate / GetSizeOf, replaced in the sdk module itself (config.py inline_replace), so
// every caller, the game's and the SDK's own, reaches this code at the cost of a direct call. FEFW_HLE_SMALL_ALLOC=1 turns it on (off by
// default: everything goes to the lifted original). Requests of 64 bytes or less with alignment 16 or less are served from 16/32/48/64-byte
// slots; anything else, and any pointer that is not one of ours, goes to the lifted original unchanged. The freeze on the frame before a
// loading screen makes 8-12 million such calls (desktop, Dec 2 2026), and the runtime-side wrappers of the same idea ([memory] small_alloc)
// halved it but cost 2-3% walking fps in their thunk round trips, which this avoids.
// Each thread keeps free lists per size and trades batches of 256 with a central list, so a thread that frees what another allocated does
// not grow without bound (thread caches with batch transfer to a central free list, as in TCMalloc's design: idea only, no code taken).
// Slot memory comes from the runtime's kernel region (nx_small_chunk) in 4 MiB chunks cut into 64 KiB pages. A thread fills its page with
// slots of every size in allocation order, as the SDK's heap keeps them: slots of one size per page cost 2.5-2.8% walking fps (desktop,
// Dec 2 2026), likely from objects the game uses together no longer sitting together. A byte per 16 bytes of each page (host memory) holds
// the size of the slot that starts there and tells Free, Reallocate and GetSizeOf whether a pointer is ours. Slots are never given back to the game's
// heap; FEFW_HLE_SMALL_ALLOC_MB (default 256) caps them, after which small requests go to the original as before.
extern "C" void f_750015d330(Ctx* c);   // the sdk module's StandardAllocator::Allocate(size, alignment), as replaced below (lifted code)

namespace {

constexpr uint64_t kSaRegion = 0x7E00000000ull;      // the runtime's kernel region (runtime/include/nxrt/memory.h kKernelBase / kKernelSize)
constexpr uint64_t kSaRegionSize = 0x100000000ull;
constexpr uint64_t kSaPage = 64ull << 10;
constexpr uint64_t kSaChunk = 4ull << 20;
constexpr int kSaClasses = 4;                         // 16, 32, 48, 64 bytes
constexpr uint32_t kSaBatch = 256;
constexpr uint32_t kSaCacheMax = 2 * kSaBatch;

// Per 64 KiB page of ours: one byte per 16 bytes, the size of the slot that starts there (1..4: size / 16; 0: none). Null: not ours.
uint8_t* g_sa_meta[kSaRegionSize / kSaPage];
struct SaSlot { SaSlot* next; };
struct SaCentral {
    int lock = 0;
    SaSlot* head[kSaClasses] = {};
    uint64_t chunk_next = 0, chunk_end = 0, pages_bytes = 0;
} g_sa;
int g_sa_full = 0;                                    // sticky: the cap is reached or the runtime gave no chunk
int g_sa_on = -1;
uint64_t g_sa_cap = 0;

struct SaCache {
    SaSlot* head[kSaClasses];
    uint32_t n[kSaClasses];
    uint64_t bump, bump_end;                          // one page for every size: slots follow each other in allocation order
};
thread_local SaCache t_sa;                            // zero-initialised, no constructor

// The central lock gives the processor away while it waits, as the runtime's nn::os::LockBusyMutex does (kernel/busy_mutex.cpp): under the
// console core model several guest threads share pinned host processors at mapped priorities, so a pure spin that outranks the holder on
// the same processor starves it (desktop, Dec 3 2026: the main thread stalled 170-410 ms about once a second with a spin here).
extern "C" __declspec(dllimport) int __stdcall SwitchToThread(void);
extern "C" __declspec(dllimport) void __stdcall Sleep(unsigned long ms);
void sa_lock() {
    for (uint32_t spins = 0;; spins++) {
        if (!__atomic_load_n(&g_sa.lock, __ATOMIC_RELAXED) && !__atomic_exchange_n(&g_sa.lock, 1, __ATOMIC_ACQUIRE)) return;
        if (spins < 64) _mm_pause();
        else if (spins < 20000) SwitchToThread();
        else Sleep(1);
    }
}
void sa_unlock() { __atomic_store_n(&g_sa.lock, 0, __ATOMIC_RELEASE); }

bool sa_enabled() {
    int v = __atomic_load_n(&g_sa_on, __ATOMIC_ACQUIRE);   // g_sa_cap is written before the release store below
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_SMALL_ALLOC");
        v = e && e[0] == '1';
        const char* m = getenv("FEFW_HLE_SMALL_ALLOC_MB");
        long mb = m ? strtol(m, nullptr, 10) : 256;
        if (mb < 16) mb = 16;
        g_sa_cap = static_cast<uint64_t>(mb) << 20;
        __atomic_store_n(&g_sa_on, v, __ATOMIC_RELEASE);
    }
    return v != 0;
}

inline uint64_t sa_slot_bytes(int cls) { return 16ull * static_cast<uint64_t>(cls + 1); }

inline bool sa_ours(uint64_t p, int* cls) {
    if (p - kSaRegion >= kSaRegionSize) return false;
    const uint8_t* meta = __atomic_load_n(&g_sa_meta[(p - kSaRegion) / kSaPage], __ATOMIC_ACQUIRE);
    if (!meta) return false;
    const uint8_t v = meta[(p & (kSaPage - 1)) >> 4];
    if (!v) return false;
    *cls = v - 1;
    return true;
}

// A new page for this thread's bump range (lock held).
bool sa_new_page_locked(SaCache& tc) {
    if (g_sa.pages_bytes + kSaPage > g_sa_cap) {
        __atomic_store_n(&g_sa_full, 1, __ATOMIC_RELAXED);
        fprintf(stderr, "fefw_hle: small allocations: the cap of %llu MiB is reached; small requests go to the SDK from now on\n",
                static_cast<unsigned long long>(g_sa_cap >> 20));
        return false;
    }
    if (g_sa.chunk_next == g_sa.chunk_end) {
        const uint64_t c = nx_small_chunk(kSaChunk);
        if (!c || c - kSaRegion >= kSaRegionSize || kSaRegionSize - (c - kSaRegion) < kSaChunk || (c & (kSaPage - 1))) {
            __atomic_store_n(&g_sa_full, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "fefw_hle: small allocations: no memory from the runtime; small requests go to the SDK from now on\n");
            return false;
        }
        g_sa.chunk_next = c;
        g_sa.chunk_end = c + kSaChunk;
    }
    uint8_t* meta = static_cast<uint8_t*>(calloc(kSaPage / 16, 1));
    if (!meta) {
        __atomic_store_n(&g_sa_full, 1, __ATOMIC_RELAXED);
        return false;
    }
    const uint64_t pg = g_sa.chunk_next;
    g_sa.chunk_next += kSaPage;
    g_sa.pages_bytes += kSaPage;
    __atomic_store_n(&g_sa_meta[(pg - kSaRegion) / kSaPage], meta, __ATOMIC_RELEASE);
    tc.bump = pg;
    tc.bump_end = pg + kSaPage;
    return true;
}

uint64_t sa_alloc(int cls) {
    SaCache& tc = t_sa;
    if (SaSlot* s = tc.head[cls]) {
        tc.head[cls] = s->next;
        tc.n[cls]--;
        return reinterpret_cast<uint64_t>(s);
    }
    if (tc.bump + sa_slot_bytes(cls) > tc.bump_end) {   // the page's last bytes, too few for this size, stay unused
        if (__atomic_load_n(&g_sa_full, __ATOMIC_RELAXED) && !__atomic_load_n(&g_sa.head[cls], __ATOMIC_RELAXED))
            return 0;                                             // full and nothing freed to take: the original, without the lock
        sa_lock();
        if (SaSlot* h = g_sa.head[cls]) {                         // a batch freed by any thread
            SaSlot* t = h;
            uint32_t n = 1;
            while (n < kSaBatch && t->next) {
                t = t->next;
                n++;
            }
            g_sa.head[cls] = t->next;
            sa_unlock();
            t->next = nullptr;
            tc.head[cls] = h->next;
            tc.n[cls] = n - 1;
            return reinterpret_cast<uint64_t>(h);
        }
        const bool ok = !__atomic_load_n(&g_sa_full, __ATOMIC_RELAXED) && sa_new_page_locked(tc);
        sa_unlock();
        if (!ok) return 0;
    }
    const uint64_t p = tc.bump;
    tc.bump += sa_slot_bytes(cls);
    g_sa_meta[(p - kSaRegion) / kSaPage][(p & (kSaPage - 1)) >> 4] = static_cast<uint8_t>(cls + 1);   // this thread's page: no other writer
    return p;
}

void sa_free(uint64_t p, int cls) {
    SaCache& tc = t_sa;
    SaSlot* s = reinterpret_cast<SaSlot*>(p);
    s->next = tc.head[cls];
    tc.head[cls] = s;
    if (++tc.n[cls] <= kSaCacheMax) return;
    SaSlot* h = tc.head[cls];   // give the first kSaBatch back
    SaSlot* t = h;
    for (uint32_t i = 1; i < kSaBatch; i++) t = t->next;
    tc.head[cls] = t->next;
    tc.n[cls] -= kSaBatch;
    sa_lock();
    t->next = g_sa.head[cls];
    g_sa.head[cls] = h;
    sa_unlock();
}

// The size class of a request, or -1 for the original.
inline int sa_class(uint64_t size, uint64_t align) {
    if (size == 0 || size > 64 || align == 0 || align > 16 || (align & (align - 1))) return -1;
    return static_cast<int>((size - 1) >> 4);
}

constexpr uint64_t kSaMainBase = 0x7100000000ull;     // the game's own module (main): runtime/include/nxrt/memory.h kMainBase up to kRemoteBase
constexpr uint64_t kSaMainEnd = 0x7200000000ull;

// Allocate: x0 = this, x1 = size, x2 = alignment; returns x0. Only calls from the game's own code (the return address in x30 inside main)
// get slots, as the runtime wrappers of the imports did: an allocator the SDK keeps for itself may sit on a region it hands to a service or
// the GPU, where a block from elsewhere would be wrong. Free, Reallocate and GetSizeOf answer for slots whoever calls them.
inline void sa_allocate(Ctx* c, void (*orig)(Ctx*), uint64_t align) {
    const int cls = sa_enabled() && c->x[30] - kSaMainBase < kSaMainEnd - kSaMainBase ? sa_class(c->x[1], align) : -1;
    if (cls >= 0)
        if (const uint64_t p = sa_alloc(cls)) {
            c->x[0] = p;
            return;
        }
    orig(c);
}

}  // namespace

// nn::mem::StandardAllocator::Allocate(size_t, size_t alignment); Allocate(size_t) passes alignment 16 and branches here.
extern "C" void nx_hle_sa_allocate_aligned(Ctx* c, void (*orig)(Ctx*)) { sa_allocate(c, orig, c->x[2]); }
// nn::mem::StandardAllocator::Free(void*): x1 = the block. Slots are only ever handed out while the switch is on, so the page table
// answers even after it (it is read once).
extern "C" void nx_hle_sa_free(Ctx* c, void (*orig)(Ctx*)) {
    int cls;
    if (sa_ours(c->x[1], &cls)) {
        sa_free(c->x[1], cls);
        return;
    }
    orig(c);
}
// nn::mem::StandardAllocator::Reallocate(void*, size_t): x1 = the block, x2 = the new size; returns x0. For a slot: the same slot when
// the size still fits, nullptr and the slot freed for size 0 (as realloc), else a block from Allocate(size, 16) (f_750015d330, this
// replacement: the size is over 64, so the lifted original serves it) with the slot's bytes copied, and the slot freed; when that fails the
// slot stays valid and nullptr is returned.
extern "C" void nx_hle_sa_reallocate(Ctx* c, void (*orig)(Ctx*)) {
    int cls;
    const uint64_t p = c->x[1], size = c->x[2];
    if (!sa_ours(p, &cls)) {
        orig(c);
        return;
    }
    if (size == 0) {
        sa_free(p, cls);
        c->x[0] = 0;
        return;
    }
    if (size <= sa_slot_bytes(cls)) {
        c->x[0] = p;
        return;
    }
    c->x[1] = size;   // x0 is still the allocator
    c->x[2] = 16;
    f_750015d330(c);
    const uint64_t q = c->x[0];
    if (!q) return;
    memcpy(reinterpret_cast<void*>(q), reinterpret_cast<const void*>(p), sa_slot_bytes(cls));
    sa_free(p, cls);
}
// nn::mem::StandardAllocator::GetSizeOf(const void*) const: x1 = the block; returns x0.
extern "C" void nx_hle_sa_get_size_of(Ctx* c, void (*orig)(Ctx*)) {
    int cls;
    if (sa_ours(c->x[1], &cls)) {
        c->x[0] = sa_slot_bytes(cls);
        return;
    }
    orig(c);
}
