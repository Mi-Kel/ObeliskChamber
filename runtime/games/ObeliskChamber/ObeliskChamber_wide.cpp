// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: outputs wider than 16:9 ([fefw] ultrawide = auto | off). Offsets are in main of update 131072 (build
// DB93B012...); the sites are in recomp/games/fefw/main.sites.
//
// Credit: the camera, UI, scissor, world-marker, 2D-effect and movie sites and what to change there were found by Kompas9, whose
// MIT-licensed "Ultrawide 3440x1440 v1.1" IPS for this build (github.com/Kompas9/Switch-Game-Patches, games/Fire-Emblem-Fortunes-Weave;
// THIRD_PARTY_NOTICES.md) does it for 43:18 with code caves. Here they are host hooks on the game's own code, with every value computed from
// the output's aspect, so any width works; the IPS itself is not used or shipped. The backdrop and off-screen indicator hooks are this
// port's own.
//
// The game draws for a 16:9 screen at any output size: the 3D camera has a fixed 16:9 aspect and the UI layouts are 1920x1080 with the
// viewport the whole output, so a wider output stretches everything sideways. With k = (output w / h) / (16 / 9):
//   camera       the perspective camera's update (0xb51420): a type-0 camera whose aspect (+0x70, +0x74) is 16 : 9 gets 16k : 9, so
//                the view gets wider at the same vertical field of view.
//   UI           the 2D draw info's projection setter (0x5769d0) copies the layout's 4x4 at x0 + 0x10; a 1920x1080 ortho (1/960, +-1/540,
//                no x translation, w 1) gets 1/(960k): the layout covers the centred 16:9 part of the output, the 3D picture the rest.
//   backdrops    a picture that spans the whole 1920 layout width (dims, menu backdrops, header bars) gets x * k in the model-view its
//                Calculate (0x595740) puts in its constant buffer, so it still covers the output; a full-height one on one edge (side
//                gradients) is stretched to the output's edge there. Children and text keep theirs. Not widened: Window panes (framed
//                panels: quest windows, the world map's frame) and two pictures that are content, not backdrop: the world map's image
//                (Img00, 1480x1080 on the right edge) and the Stats / roster screen's frame (a 1920x1080 Bg directly under the layout's
//                root, its frame painted into the texture). (Not in Kompas9's patch.)
//   scissor      the scissor pane (0x5975a0) works out its rectangle in viewport pixels from the layout size, not the matrix: when the
//                draw info's x scale is ours the left edge and width are scaled by 1/k about the viewport's centre.
//   markers      world-to-screen into 1920x1080 UI units (x * 960 + 960) at 13 sites: x * k, as the camera is k times wider. The
//                off-screen indicator (0x18f3760, x * 960 against its box; not in Kompas9's patch) gets the same. The world map's spots
//                (0x156bf44) are skipped outside 0..1920 plus a margin: those bounds move out by 960 (k - 1) a side; a second test
//                (0x156c0fc, x within -100..2020), the 13 of the route drawing (x within 0..1920) and the on-screen test it calls per
//                segment (0x13834b0) get x moved toward the centre by 1/k for their compares (#156).
//   2D effects   the effect draw (0xb76680) builds its own ortho from the effect's screen size: a 16:9 one gets 1/k, and the two full-
//                target scissors of the call are cut to the centred 16:9 part (particles off the 16:9 screen stay hidden, as on the
//                console); the scissor is put back to the whole target at its end.
//   stat chart   the unit screen's radar polygons (0x17d8e80) are built by the game from the layout's Locator panes in 1920x1080 layout pixels
//                and drawn in its own 2D primitive buffer over the whole output, not through a pane: their x gets 960 + (x - 960) / k.
//   map routes   the world / quest map's location dots (0x16bb860) and route lines (0x16bd660) are pushed into the same buffer in
//                1920x1080 layout pixels: every vertex a batch pushed gets the same x at the batch's end, so they stay on the map picture.
//   movies       the movie draw (0x1904aa0) clears the target to opaque black and draws into the centred 16:9 viewport; a midhook in
//                front of its tail-called draw draws, puts the viewport back to the whole target and returns.
// Outputs narrower than 16:9 are not widened: ObeliskChamber_res.cpp fits the output to 16:9 inside them and the window letterboxes it. Wider than
// 3840 (the game's window textures; 5120x1440) ObeliskChamber_res.cpp keeps the shape at 3840 wide and the window scales it up.
#include "ObeliskChamber_game.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "fefw";

// ---- sites (module offsets) ---------------------------------------------------------------------------------------------------------
constexpr uint64_t kCameraUpdate = 0xb51440;      // after the prologue of 0xb51420: x0 = the camera
constexpr uint64_t kCamType = 0xc;                // u32: 0 = the perspective cameras the patch widens
constexpr uint64_t kCamAspect = 0x70;             // f32 x2: aspect numerator, denominator (16, 9)
constexpr uint64_t kProjSet = 0x576a10;           // `ret` of 0x5769d0: x0 + 0x10 = the 4x4 just copied (row major)
constexpr uint64_t kPictureCalc = 0x595784;       // nn::ui2d Picture::Calculate (0x595740) after its LoadMtx: x19 = the pane, x20 = the draw info
[[maybe_unused]] constexpr uint64_t kWindowCalc = 0x5af0b8;        // nn::ui2d Window::Calculate (0x5af080) after its LoadMtx: x20 = the pane, x19 = the draw info
constexpr uint64_t kDrawModelView = 0x80;         // in the draw info: 3x4, the model-view of the pane being calculated
constexpr uint64_t kPaneSize = 0x50;              // f32 w, h
constexpr uint64_t kPaneBase = 0x5b;              // u8: base position, bits 0-1 horizontal (0 centre, 1 left, 2 right)
constexpr uint64_t kPaneGlbMtx = 0x70;            // 3x4 row major
constexpr uint64_t kPaneParent = 0x18;            // nn::ui2d::Pane*: the parent (null at the root)
constexpr uint64_t kPaneName = 0xb0;              // char[24 + 1] (0x56fd88 compares it with "RootPane" while walking up through +0x18)
constexpr uint64_t kScissor = 0x5976d4;           // in 0x5975a0: s3 viewport x, s2 viewport w, s5 left edge, s7 width; x1 = draw info
constexpr uint64_t kMarkersS1[] = {0xb81bfc, 0xd939cc, 0xd943c4, 0xd94528, 0xd94670, 0xd947b8, 0xd94900, 0xd94a44,
                                   0xd94b88, 0xd94ccc, 0x1912700, 0x19131ec};   // `fmadd s1, s1, s2, s2` (s2 = 960)
constexpr uint64_t kMarkerS2 = 0xa7f148;          // `fmadd s2, s2, s3, s3` (s3 = 960)
constexpr uint64_t kEdgeMarker = 0x18f38c0;       // `fmul s3, s2, s1` (s2 = 960) in the off-screen indicator 0x18f3760
// The world map (#156). The spot drawer 0x156b8c0 draws the place icons and calls the route drawer 0x156d680 (at 0x156cb50). Every
// position below comes from the world-to-screen helper 0xa7f080, whose x the marker hook (kMarkerS2) has already widened, so each test
// compares a widened x with bounds made for 16:9; the hooks give the tests the output's width.
//   spots   kSpotCull: x within -m..1920+m (m from the icon's size), else the spot is skipped (to 0x156bde0, the next spot);
//           kSpotCull2: after the icon position is converted again, x within -100..2020, else skipped (0x156bdc0).
//   routes  kRouteBounds: the route loop's bounds, x -50..1970 by y -50..1130, kept on the stack; a route outside is skipped.
//           kRouteXTests, three groups with the same `fcmp s0, #0.0` / 1920 shape (s0 is overwritten with y after each):
//             0x156df34, 0x156e674, 0x156f89c   the per-point loops that push the small route dots (skip that dot);
//             0x156f37c ... 0x156f504, 0x156ffbc, 0x1570a98   one per route point (10): the first on screen draws the route
//                                              (0x1570acc, the line strip); all off: the 12-point fallback below;
//             0x1383588   in 0x13834b0, called only there (0x156f2c0 ... 0x156f370, 12 points, margin 0): x within -m..1920+m.
constexpr uint64_t kSpotCull = 0x156bf44;         // `fcmp s1, s0`: s1 / s2 = left / right bound
constexpr uint64_t kSpotCull2 = 0x156c0fc;        // `fcmp s0, s1`: s0 = x, against -100 then 2020
constexpr uint64_t kRouteXTests[] = {0x156df34, 0x156e674, 0x156f89c,
                                     0x156f37c, 0x156f3b4, 0x156f3ec, 0x156f424, 0x156f45c, 0x156f494, 0x156f4cc, 0x156f504,
                                     0x156ffbc, 0x1570a98,
                                     0x1383588};   // `fcmp s2, s0`, s0 = x
// bounds at sp + 0x12c (x and y low, one slot) and sp + 0x128 (x high), both stored by `str w12, [sp, #0x124]` (y high)
constexpr uint64_t kRouteBounds = 0x156d7fc;
constexpr uint64_t kFxOrtho = 0xb768d4;           // in 0xb76680: x22 = the effect's screen size (s32 w, h), the ortho at sp + 0x80
constexpr uint64_t kFxScissor1 = 0xb76bb0;        // `blr x8`: SetScissor(x0 = command wrapper, 0, 0, w, h) (vtable + 0x58)
constexpr uint64_t kFxScissor2 = 0xb76cfc;
constexpr uint64_t kFxEnd = 0xb76d9c;             // the epilogue
constexpr uint64_t kStatGraph = 0x17d90b0;        // in 0x17d8e80 (the stat radar chart): after the 8 ring vertices are computed; sp + 0x20 = 8 x (x, y), sp + 0x10 = centre x
// world / quest map: the dots batch (0x16bb860) and the route lines batch (0x16bd660), each between the renderer's batch start (0x19ca6c0)
// and batch end (0x19ca3e0); the vertex pushes are inlined in between and the only calls are renderer state setters and vector growth
constexpr uint64_t kDotsStart = 0x16bbe98;        // `ldr x0, [x0]`: [x0] = the 2D renderer, before its batch start
constexpr uint64_t kDotsEnd = 0x16bcef8;          // the epilogue, after every batch of the function has ended
constexpr uint64_t kLinesStart = 0x16bd704;       // `str wzr, [x8, x9]`: x0 = the 2D renderer, before its batch start
constexpr uint64_t kLinesEnd = 0x16bdfbc;         // where every path out of the vertex loop meets, before the tail-called batch end
// the 2D renderer's primitive buffer: vertices of 40 bytes (x, y f32 at +0, in 1920x1080 layout pixels), a push takes index count + 1
// and writes the vertex only while count <= 0x3fffe
constexpr uint64_t kPrimVerts = 0x4ac0;           // vertex array pointer
constexpr uint64_t kPrimCount = 0x4b00;           // s32: the last index pushed, -1 while the frame's buffer is empty
constexpr uint32_t kPrimMaxIndex = 0x3ffff;
constexpr uint64_t kPrimStride = 40;
constexpr uint64_t kMovieTarget = 0x1904b5c;      // in 0x1904aa0, after the target is set: [x19] = command wrapper, x20 + 0x10 = s32 w, h
constexpr uint64_t kMovieDraw = 0x1904c20;        // midhook: the draw is tail-called next (vtable + 0x110 with 3, 0)

// the command wrapper's virtual functions (used by 0xb76680 and 0x1904aa0)
constexpr uint64_t kVfViewport = 0x48;            // (x, y, w, h)
constexpr uint64_t kVfScissor = 0x58;             // (x, y, w, h)
constexpr uint64_t kVfClearColor = 0x90;          // (index, const float rgba[4]*)
constexpr uint64_t kVfDraw = 0x110;               // the movie's draw (3, 0)

constexpr uint32_t kInv960 = 0x3a888889;          // 1/960: a 1920 wide ortho
constexpr uint32_t kInv540 = 0x3af2b9d6;          // 1/540: 1080 high
constexpr uint32_t kOne = 0x3f800000;

enum Counter { kCCamera, kCUi, kCBackdrop, kCScissor, kCMarker, kCEdge, kCFxOrtho, kCFxScissor, kCMovie, kCStatGraph, kCMapRoutes, kCSpot, kCCount };
constexpr const char* kCounterNames[kCCount] = {"camera",     "UI projection", "full-width pane",   "list scissor", "world marker",
                                               "off-screen marker", "2D effect", "2D effect scissor", "movie", "stat chart",
                                               "map batch", "map spot"};
static_assert(kCCount == WideInfo::kCounters, "ObeliskChamber_game.h WideInfo::kCounters");

struct Wide {
    uint64_t base = 0x7100000000ull;
    bool active = false;
    int out_w = 0, out_h = 0;
    float k = 1.0f;
    float inv_k = 1.0f;
    uint32_t ui_scale = 0;          // the bits of 1/(960k) written into UI projections
    float cam_aspect_num = 16.0f;   // 9 * w / h
    std::vector<uint32_t> hooks;
    bool map_diag = false;          // [fefw] ultrawide_map_diag: log what the map batches leave unsqueezed
    std::atomic<uint64_t> count[kCCount] = {};
    std::atomic<bool> logged[kCCount] = {};
};

Wide& ws() {
    static Wide w;
    return w;
}

template <class T> T rdv(uint64_t a) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v);
    return v;
}
template <class T> void wrv(uint64_t a, T v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof v); }
uint32_t fbits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// Counts a hook's work; the first time, a log line with what it did.
bool first(Counter which) {
    Wide& w = ws();
    w.count[which].fetch_add(1, std::memory_order_relaxed);
    return !w.logged[which].load(std::memory_order_relaxed) && !w.logged[which].exchange(true);
}

// The guest function in slot `slot` of the object's vtable, or 0.
uint64_t vfn(uint64_t obj, uint64_t slot) {
    if (!obj || !mem::is_mapped(obj, 8)) return 0;
    const uint64_t vt = rdv<uint64_t>(obj);
    if (!vt || !mem::is_mapped(vt + slot, 8)) return 0;
    return rdv<uint64_t>(vt + slot);
}

// Calls fn(x0..x4) on the guest thread's context and puts every register back: the site's code goes on as if nothing ran.
void call_keep(::Ctx* c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    const ::Ctx saved = *c;
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3, c->x[4] = a4;
    dispatch_call(c, fn);
    *c = saved;
}

// The centred part of a w wide target that a 16:9 picture covers once the target is k times wider: x and width.
void centred(int32_t w, float inv_k, int32_t* x, int32_t* cw) {
    const int32_t inner = std::clamp(static_cast<int32_t>(std::lround(w * inv_k)), 1, w);
    *x = (w - inner) / 2;
    *cw = w - 2 * *x;
}

// ---- camera ------------------------------------------------------------------------------------------------------------------------------
void hook_camera(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    const uint64_t cam = c->x[0];
    if (rdv<uint32_t>(cam + kCamType) != 0) return;
    if (rdv<float>(cam + kCamAspect) != 16.0f || rdv<float>(cam + kCamAspect + 4) != 9.0f) return;
    wrv<float>(cam + kCamAspect, w.cam_aspect_num);
    if (first(kCCamera)) NXLOG_I(kTag, "ultrawide: camera 0x%llx aspect 16:9 -> %.3f:9", static_cast<unsigned long long>(cam), w.cam_aspect_num);
}

// ---- UI projection and the scissor pane ---------------------------------------------------------------------------------------------------
void hook_projection(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    const uint64_t m = c->x[0] + 0x10;
    if (rdv<uint32_t>(m) != kInv960 || (rdv<uint32_t>(m + 0x14) & 0x7fffffff) != kInv540) return;
    if (rdv<uint64_t>(m + 4) != 0 || (rdv<uint32_t>(m + 0xc) & 0x7fffffff) != 0 || rdv<uint32_t>(m + 0x3c) != kOne) return;
    wrv<uint32_t>(m, w.ui_scale);
    if (first(kCUi)) NXLOG_I(kTag, "ultrawide: 1920x1080 UI projection (draw info 0x%llx): x scale 1/960 -> 1/%.1f, the UI in the centred 16:9 area",
                             static_cast<unsigned long long>(c->x[0]), 960.0 * w.k);
}

// The pane's name (nn::ui2d keeps it inline, at most 24 characters), compared with a C string.
bool pane_named(uint64_t pane, const char* name) {
    if (!pane) return false;
    const char* n = reinterpret_cast<const char*>(pane + kPaneName);
    return std::strncmp(n, name, 24) == 0;
}

// Pictures that span the layout but are content, not a backdrop, so they keep their 16:9 shape (found with a test mod that logged every
// widened pane by name, size and parent on the Stats, roster, World Map and quest screens):
//   Img00, 1480x1080   the world map's image (RootPane/Right/L_Img/Img00), on the right edge
//   Bg, 1920x1080      the Stats / roster screen's frame, painted into the texture, directly under the root (RootPane or, while the layout
//                      is built, __NewRoot__); the header bar Bg under the same root is 1920x200 and stays widened
bool keep_16_9(uint64_t pane, float w, float h) {
    if (pane_named(pane, "Img00")) return w == 1480.0f && h == 1080.0f;
    if (pane_named(pane, "Bg") && w == 1920.0f && h == 1080.0f) {
        const uint64_t parent = rdv<uint64_t>(pane + kPaneParent);
        return pane_named(parent, "RootPane") || pane_named(parent, "__NewRoot__");
    }
    return false;
}

// [fefw] ultrawide_images: what a picture covering the whole 1920x1080 layout (an illustration, a loading or title screen) becomes on a wider
// output. fill (default): scaled by k in both directions about the centre, so it covers the output at its own shape (the top and bottom
// each lose (1 - 1/k) / 2 of it); fit: left at 16:9 in the centre, like the movies; stretch: x * k only (before this setting).
enum class ImageMode { Fill, Fit, Stretch };
ImageMode image_mode() {
    static const ImageMode m = [] {
        std::string v = config_get_str("fefw", "ultrawide_images", "fill");
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (v == "fit") return ImageMode::Fit;
        if (v == "stretch") return ImageMode::Stretch;
        if (v != "fill") NXLOG_W(kTag, "[fefw] ultrawide_images = %s is not known: fill", v.c_str());
        return ImageMode::Fill;
    }();
    return m;
}

// A picture that spans the whole 1920 wide layout (a dim, a menu backdrop) is drawn k times wider, so it covers the output: its
// Calculate copies the pane's global matrix into the draw info's model-view (LoadMtx) and from there into the pane's constant buffer; the
// model-view's x row is scaled in between. The pane's own matrix, and so its children, stay as they are. Text boxes are not pictures.
// One log line per distinct pane the edge rule looks at (vtable, size, extent; at most 32), with what it did.
void log_edge_pane(uint64_t pane, float pw, float ph, float left, float right, const char* what) {
    static std::mutex mu;
    static std::vector<uint64_t> seen;
    const uint64_t vt = rdv<uint64_t>(pane) - ws().base;
    const uint64_t key = vt * 0x9e3779b97f4a7c15ull ^ (static_cast<uint64_t>(std::lround(pw)) << 48) ^ (static_cast<uint64_t>(std::lround(ph)) << 32) ^
                         (static_cast<uint64_t>(std::lround(left + 4096.0f)) << 16) ^ static_cast<uint64_t>(std::lround(right + 4096.0f));
    {
        std::lock_guard<std::mutex> lk(mu);
        if (seen.size() >= 32 || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
    }
    char name[25] = {};
    std::memcpy(name, reinterpret_cast<const char*>(pane + kPaneName), 24);
    NXLOG_I(kTag, "ultrawide: edge pane '%s' (vtable 0x%llx, %.0fx%.0f, x %.0f..%.0f) %s", name, static_cast<unsigned long long>(vt), pw, ph, left, right,
            what);
}

void widen_pane(uint64_t pane, uint64_t info) {
    Wide& w = ws();
    if (rdv<uint32_t>(info + 0x10) != w.ui_scale) return;
    const uint64_t m = pane + kPaneGlbMtx;
    const float m00 = rdv<float>(m), m01 = rdv<float>(m + 4), m03 = rdv<float>(m + 0xc), pw = rdv<float>(pane + kPaneSize);
    if (!(m00 > 0.0f) || m01 != 0.0f || !(pw > 0.0f)) return;
    const int hpos = rdv<uint8_t>(pane + kPaneBase) & 3;
    const float left = m03 + m00 * (hpos == 1 ? 0.0f : hpos == 2 ? -pw : -0.5f * pw), right = left + m00 * pw;
    // Full-width backdrops may zoom beyond both edges. A single-edge pane must
    // meet the edge, so the oversized, clipped minimap image is not stretched.
    const bool covers_width = left <= -958.0f && right >= 958.0f;
    const bool at_left = covers_width || std::fabs(left + 960.0f) <= 2.0f;
    const bool at_right = covers_width || std::fabs(right - 960.0f) <= 2.0f;
    if (!at_left && !at_right) return;
    if (keep_16_9(pane, pw, rdv<float>(pane + kPaneSize + 4))) return;
    const uint64_t mv = info + kDrawModelView;
    // A picture covering the whole layout in both directions and centred (an illustration, a loading or title screen) keeps its shape
    // instead of being stretched sideways by k ([fefw] ultrawide_images; technique from EmblemWeave cd38152, moistman7).
    const float ph = rdv<float>(pane + kPaneSize + 4), m11 = rdv<float>(m + 0x14), m13 = rdv<float>(m + 0x1c);
    const bool full_screen = covers_width && std::fabs(ph * m11) >= 1070.0f && std::fabs(m13) <= 20.0f && std::fabs(m03) <= 20.0f;
    if (full_screen && image_mode() != ImageMode::Stretch) {
        if (image_mode() == ImageMode::Fill) {
            for (int i = 0; i < 4; ++i) wrv<float>(mv + 4 * i, rdv<float>(mv + 4 * i) * w.k);                 // x row
            for (int i = 0; i < 4; ++i) wrv<float>(mv + 0x10 + 4 * i, rdv<float>(mv + 0x10 + 4 * i) * w.k);   // y row
        }
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            NXLOG_I(kTag, "ultrawide: full-screen picture (vtable 0x%llx, %.0fx%.0f) %s", static_cast<unsigned long long>(rdv<uint64_t>(pane) - w.base), pw,
                    ph, image_mode() == ImageMode::Fill ? "zoomed to fill the output at its own shape" : "kept at 16:9 in the centre");
        return;
    }
    // x' = a x + b in layout units: a full-width pane scales about the centre; a full-height one on one edge reaches the output's edge there
    float a = w.k, b = 0.0f;
    if (!(at_left && at_right)) {
        if (std::fabs(ph * m11) < 1000.0f) return;
        // A picture on one edge wider than half the layout: the title screen's dark menu panel (1416 wide on the left) is a side backdrop and
        // is stretched to the output's edge with `fill` and `stretch` (#156 follow-up: it ended at the 16:9 edge, leaving the 3D scene bare
        // beside it). With `fit` it stays at 16:9, so it does not reach into the bars (risk R12, upstream 83906e5, moistman7). The world map's
        // art (Img00, 1480 wide on the right) is content and kept at 16:9 by keep_16_9 above in every mode.
        if (right - left > 960.0f && image_mode() == ImageMode::Fit) {
            log_edge_pane(pane, pw, ph, left, right, "kept at 16:9 (wide one-edge picture, ultrawide_images = fit)");
            return;
        }
        const float edge = 960.0f * w.k;
        if (at_left) a = (right + edge) / (right - left), b = right - a * right;
        else a = (right - left + (edge - right)) / (right - left), b = left - a * left;   // keeps the left edge, the right one goes to +edge
    }
    for (int i = 0; i < 3; ++i) wrv<float>(mv + 4 * i, rdv<float>(mv + 4 * i) * a);
    wrv<float>(mv + 0xc, rdv<float>(mv + 0xc) * a + b);
    if (!(at_left && at_right)) log_edge_pane(pane, pw, ph, left, right, "picture stretched to the output's edge");
    if (first(kCBackdrop))
        NXLOG_I(kTag, "ultrawide: full-width / edge pane (vtable 0x%llx, %.0fx%.0f, x %.0f..%.0f) drawn x %.0f..%.0f",
                static_cast<unsigned long long>(rdv<uint64_t>(pane) - w.base), pw, rdv<float>(pane + kPaneSize + 4), left, right, a * left + b, a * right + b);
}
void hook_picture_calc(::Ctx* c, uint64_t, void*) { widen_pane(c->x[19], c->x[20]); }
// Window::Calculate (kWindowCalc, still a site in main.sites) is no longer hooked: every full-width Window seen is a framed panel
// (RootPane/Alpha/N_Menu/Wdw 1920x568, the world map's Right/L_Map/N_Top/Map_Base) that looked stretched when widened.

void hook_scissor(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    if (rdv<uint32_t>(c->x[1] + 0x10) != w.ui_scale) return;
    const float centre = c->v[3].f[0] + c->v[2].f[0] * 0.5f;
    const float left = c->v[5].f[0], width = c->v[7].f[0];
    c->v[5].f[0] = centre + (left - centre) * w.inv_k;
    c->v[7].f[0] = width * w.inv_k;
    if (first(kCScissor))
        NXLOG_I(kTag, "ultrawide: scissor pane x %.1f w %.1f -> x %.1f w %.1f (viewport %.0f wide)", left, width, c->v[5].f[0], c->v[7].f[0],
                c->v[2].f[0]);
}

// ---- stat radar chart ---------------------------------------------------------------------------------------------------------------------
// The unit screen's stat charts (L_BasicStatusGraph / L_BattleStatusGraph / L_GrowthRateGraph) are not a pane: the game reads the layout's
// 8 Locator panes, builds the polygon in 1920x1080 layout pixels and pushes the triangles into its own 2D primitive buffer, which is mapped
// over the whole output, so on a wide output it ended up stretched and displaced from the circle drawn by the layout. Put the x values on
// the centred 16:9 area: x' = 960 + (x - 960) / k, for the 8 ring points and the centre point.
void hook_stat_graph(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    const uint64_t sp = c->x[31];
    auto fix = [&](uint64_t a) { wrv<float>(a, 960.0f + (rdv<float>(a) - 960.0f) * w.inv_k); };
    for (int i = 0; i < 8; ++i) fix(sp + 0x20 + 8 * i);
    fix(sp + 0x10);
    if (first(kCStatGraph)) NXLOG_I(kTag, "ultrawide: stat chart polygon x scaled by %.4f about 960", w.inv_k);
}

// ---- map routes ---------------------------------------------------------------------------------------------------------------------------
// The world / quest map's location dots and the route lines between them are written straight into the same 2D primitive buffer, in 1920x1080
// layout pixels, while the map picture is a pane drawn in the centred 16:9 area: on a wide output they spread sideways past it. Each of the
// two batches is bracketed: at its start the buffer's vertex count is noted, at its end every vertex pushed since gets x' = 960 + (x - 960) / k.
struct MapBatch {
    uint64_t renderer = 0;
    int32_t count0 = 0;   // signed: -1 when the batch is the frame's first draw (the world map's dark route outline is)
    bool open = false;
};
thread_local MapBatch t_dots, t_lines;

// [fefw] ultrawide_map_diag (debug, #66): the index ranges the map batches squeezed this frame, so the end of the dots batch can list
// what else is in the buffer (the thick dark route curves on the world map are not squeezed and their drawer is not known yet).
struct MapDiag {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;   // [first, last] indices squeezed this frame, in push order
    uint32_t last_end = 0;
    uint64_t lines_renderer = 0;
    int64_t next_ms = 0;
    int reports = 0;
};
thread_local MapDiag t_diag;

void map_batch_start(MapBatch& b, uint64_t renderer) {
    b.open = false;
    if (!renderer || !mem::is_mapped(renderer + kPrimCount, 4)) return;
    b.renderer = renderer;
    b.count0 = rdv<int32_t>(renderer + kPrimCount);
    if (b.count0 < -1 || b.count0 > static_cast<int32_t>(kPrimMaxIndex)) return;
    b.open = true;
    if (ws().map_diag && (b.count0 < 0 || static_cast<uint32_t>(b.count0) < t_diag.last_end)) t_diag.ranges.clear();   // a new frame
}
void map_batch_end(MapBatch& b) {
    if (!b.open) return;
    b.open = false;
    // Indices are signed: a batch that opens the frame starts at -1 and pushes from index 0. Read as unsigned, -1 made every such batch look
    // as if the count had gone back, and it was left wide (#66: the world map's thick dark route outline, drawn first, before the white line).
    const int32_t count1 = rdv<int32_t>(b.renderer + kPrimCount);
    if (count1 <= b.count0) return;   // nothing pushed, or the count went back
    const uint32_t first_idx = static_cast<uint32_t>(b.count0 + 1);
    const uint32_t last = std::min(static_cast<uint32_t>(count1), kPrimMaxIndex);
    if (last < first_idx) return;
    const uint32_t n = last - first_idx + 1;
    const uint64_t verts = rdv<uint64_t>(b.renderer + kPrimVerts);
    const uint64_t from = verts + static_cast<uint64_t>(first_idx) * kPrimStride;
    if (!verts || !mem::is_mapped(from, static_cast<uint64_t>(n) * kPrimStride)) return;
    const float inv_k = ws().inv_k;
    for (uint64_t a = from, end = verts + (static_cast<uint64_t>(last) + 1) * kPrimStride; a < end; a += kPrimStride)
        wrv<float>(a, 960.0f + (rdv<float>(a) - 960.0f) * inv_k);
    if (first(kCMapRoutes)) NXLOG_I(kTag, "ultrawide: map batch of %u vertices: x scaled by %.4f about 960", n, inv_k);
    if (ws().map_diag) {
        t_diag.ranges.emplace_back(first_idx, last);
        t_diag.last_end = last;
    }
}

// Lists the buffer's vertices 0 .. last that no map batch squeezed this frame, as runs of consecutive indices: count, x and y range,
// the first vertex's colour word. At most once every 2 s, 12 reports in all.
void map_diag_report(uint64_t renderer) {
    MapDiag& d = t_diag;
    if (d.reports >= 12 || !renderer || !mem::is_mapped(renderer + kPrimVerts, 8)) return;
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now < d.next_ms) return;
    d.next_ms = now + 2000;
    ++d.reports;
    const int32_t raw = rdv<int32_t>(renderer + kPrimCount);
    if (raw < 0) return;
    const uint32_t count = std::min(static_cast<uint32_t>(raw), kPrimMaxIndex);   // the last index; vertices 0 .. count
    const uint64_t verts = rdv<uint64_t>(renderer + kPrimVerts);
    if (!verts || !mem::is_mapped(verts, (static_cast<uint64_t>(count) + 1) * kPrimStride)) return;
    uint64_t squeezed = 0;
    for (const auto& r : d.ranges) squeezed += r.second - r.first + 1;
    NXLOG_I(kTag, "ultrawide map diag %d: %u vertices in the buffer (0 .. last), %zu batches squeezed (%llu vertices), lines renderer %s the dots one",
            d.reports, count + 1, d.ranges.size(), static_cast<unsigned long long>(squeezed),
            d.lines_renderer == renderer ? "is" : (d.lines_renderer ? "is not" : "not seen, so not compared with"));
    auto covered = [&](uint32_t i) {
        for (const auto& r : d.ranges)
            if (i >= r.first && i <= r.second) return true;
        return false;
    };
    int runs = 0;
    for (uint32_t i = 0; i <= count && runs < 24;) {
        if (covered(i)) { ++i; continue; }
        const uint32_t a = i;
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
        const uint32_t colour = rdv<uint32_t>(verts + a * kPrimStride + 0x18);
        for (; i <= count && !covered(i); ++i) {
            const float x = rdv<float>(verts + i * kPrimStride), y = rdv<float>(verts + i * kPrimStride + 4);
            x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
        }
        NXLOG_I(kTag, "ultrawide map diag %d: not squeezed: indices %u..%u (%u), x %.1f..%.1f, y %.1f..%.1f, colour 0x%08x", d.reports, a,
                i - 1, i - a, x0, x1, y0, y1, colour);
        ++runs;
    }
    for (const auto& r : d.ranges) {
        float x0 = 1e9f, x1 = -1e9f;
        for (uint32_t i = r.first; i <= r.second && i <= count; ++i) {
            const float x = rdv<float>(verts + i * kPrimStride);
            x0 = std::min(x0, x); x1 = std::max(x1, x);
        }
        NXLOG_I(kTag, "ultrawide map diag %d: squeezed: indices %u..%u (%u), x now %.1f..%.1f, colour 0x%08x", d.reports, r.first, r.second,
                r.second - r.first + 1, x0, x1, rdv<uint32_t>(verts + r.first * kPrimStride + 0x18));
    }
}
void hook_dots_start(::Ctx* c, uint64_t, void*) {
    map_batch_start(t_dots, mem::is_mapped(c->x[0], 8) ? rdv<uint64_t>(c->x[0]) : 0);
}
void hook_dots_end(::Ctx*, uint64_t, void*) {
    const uint64_t renderer = t_dots.renderer;
    map_batch_end(t_dots);
    if (ws().map_diag) map_diag_report(renderer);
}
void hook_lines_start(::Ctx* c, uint64_t, void*) {
    map_batch_start(t_lines, c->x[0]);
    if (ws().map_diag) t_diag.lines_renderer = c->x[0];
}
void hook_lines_end(::Ctx*, uint64_t, void*) { map_batch_end(t_lines); }

// ---- world markers ------------------------------------------------------------------------------------------------------------------------
void hook_marker_s1(::Ctx* c, uint64_t, void*) {
    c->v[1].f[0] *= ws().k;
    if (first(kCMarker)) NXLOG_I(kTag, "ultrawide: world marker x scaled by %.4f", ws().k);
}
void hook_marker_s2(::Ctx* c, uint64_t, void*) {
    c->v[2].f[0] *= ws().k;
    if (first(kCMarker)) NXLOG_I(kTag, "ultrawide: world marker x scaled by %.4f", ws().k);
}
void hook_edge_marker(::Ctx* c, uint64_t, void*) {
    c->v[1].f[0] *= ws().k;
    if (first(kCEdge)) NXLOG_I(kTag, "ultrawide: off-screen indicator x scaled by %.4f", ws().k);
}
// The world map's spots (place icons) are skipped when their screen position, already widened by the marker hook, is outside the 1920x1080
// layout plus the icon's margin: the bounds move out to the output's edges, 960 (k - 1) layout units on each side (#156).
void hook_spot_cull(::Ctx* c, uint64_t, void*) {
    const float d = 960.0f * (ws().k - 1.0f);
    c->v[1].f[0] -= d;
    c->v[2].f[0] += d;
    if (first(kCSpot)) NXLOG_I(kTag, "ultrawide: world map spots shown out to the output's edges (bounds widened by %.0f layout units a side)", d);
}
// The second test compares x (s0) with fixed bounds (-100 and 2020, loaded just before each compare): x is moved toward the centre by 1/k
// for these two compares only (s0 is not read again before it is reloaded with y).
void hook_spot_cull2(::Ctx* c, uint64_t, void*) {
    c->v[0].f[0] = 960.0f + (c->v[0].f[0] - 960.0f) / ws().k;
}
void hook_route_bounds(::Ctx* c, uint64_t, void*) {
    const uint64_t sp = c->x[31];
    if (!mem::is_mapped(sp + 0x128, 8)) return;
    const float d = 960.0f * (ws().k - 1.0f);
    const float lo = rdv<float>(sp + 0x12c), hi = rdv<float>(sp + 0x128);
    if (!(lo < 0.0f && hi > 1920.0f)) return;   // not the -50 / 1970 this build stores
    wrv<float>(sp + 0x128, hi + d);
    wrv<float>(sp + 0x12c, lo - d);   // also the y low bound (one slot for both): routes just above the screen are then kept too, harmless
    if (first(kCSpot)) NXLOG_I(kTag, "ultrawide: world map route bounds x %.0f..%.0f -> %.0f..%.0f", lo, hi, lo - d, hi + d);
}

// ---- 2D effects -----------------------------------------------------------------------------------------------------------------------------
struct FxCall {
    uint64_t sp = 0;        // the effect draw's frame (0: none of ours)
    uint64_t cmd = 0;       // the command wrapper the scissor went to
    int32_t w = 0, h = 0;   // its target, for the scissor at the end
    bool clipped = false;
};
thread_local FxCall t_fx;

void hook_fx_ortho(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    t_fx = FxCall();
    const uint64_t size = c->x[22], sp = c->x[31], m = sp + 0x80;
    const int32_t sw = rdv<int32_t>(size), sh = rdv<int32_t>(size + 4);
    if (sw <= 0 || sh <= 0 || static_cast<int64_t>(sw) * 9 != static_cast<int64_t>(sh) * 16) return;
    if (rdv<float>(m) != 2.0f / static_cast<float>(sw) || (rdv<uint32_t>(m + 0xc) & 0x7fffffff) != 0 || rdv<uint32_t>(m + 0x3c) != kOne) return;
    wrv<float>(m, rdv<float>(m) * w.inv_k);
    t_fx.sp = sp;
    if (first(kCFxOrtho)) NXLOG_I(kTag, "ultrawide: 2D effect screen %dx%d: x scale /%.4f", sw, sh, w.k);
}

void hook_fx_scissor(::Ctx* c, uint64_t, void*) {
    if (!t_fx.sp || t_fx.sp != c->x[31]) return;
    const int32_t x = static_cast<int32_t>(c->x[1]), y = static_cast<int32_t>(c->x[2]), tw = static_cast<int32_t>(c->x[3]),
                  th = static_cast<int32_t>(c->x[4]);
    if (x != 0 || y != 0 || tw <= 0 || th <= 0) return;
    int32_t cx = 0, cw = tw;
    centred(tw, ws().inv_k, &cx, &cw);
    c->x[1] = static_cast<uint32_t>(cx);
    c->x[3] = static_cast<uint32_t>(cw);
    t_fx.cmd = c->x[0];
    t_fx.w = tw;
    t_fx.h = th;
    t_fx.clipped = true;
    if (first(kCFxScissor)) NXLOG_I(kTag, "ultrawide: 2D effect scissor on a %dx%d target: x %d w %d", tw, th, cx, cw);
}

void hook_fx_end(::Ctx* c, uint64_t, void*) {
    const FxCall f = t_fx;
    t_fx = FxCall();
    if (!f.clipped || f.sp != c->x[31]) return;
    if (const uint64_t fn = vfn(f.cmd, kVfScissor)) call_keep(c, fn, f.cmd, 0, 0, static_cast<uint32_t>(f.w), static_cast<uint32_t>(f.h));
}

// ---- movies ------------------------------------------------------------------------------------------------------------------------------------
struct MovieCall {
    uint64_t sp = 0;
    int32_t w = 0, h = 0;
};
thread_local MovieCall t_movie;

void hook_movie_target(::Ctx* c, uint64_t, void*) {
    t_movie = MovieCall();
    const uint64_t cmd = rdv<uint64_t>(c->x[19]);
    const int32_t tw = rdv<int32_t>(c->x[20] + 0x10), th = rdv<int32_t>(c->x[20] + 0x14);
    if (tw <= 0 || th <= 0 || static_cast<int64_t>(tw) * 9 <= static_cast<int64_t>(th) * 16) return;   // only a target wider than 16:9
    const uint64_t clear = vfn(cmd, kVfClearColor), viewport = vfn(cmd, kVfViewport), draw = vfn(cmd, kVfDraw);
    if (!clear || !viewport || !draw) return;
    // opaque black over the whole target (the scissor is the whole target here), from a colour below the guest's stack
    {
        const ::Ctx saved = *c;
        const uint64_t sp = (c->x[31] - 0x40) & ~0xfull;
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        std::memcpy(reinterpret_cast<void*>(sp), black, sizeof black);
        c->x[31] = sp;
        c->x[0] = cmd, c->x[1] = 0, c->x[2] = sp;
        dispatch_call(c, clear);
        *c = saved;
    }
    const int32_t inner = std::min(tw, static_cast<int32_t>(std::lround(th * 16.0 / 9.0)));
    const int32_t x = (tw - inner) / 2;
    call_keep(c, viewport, cmd, static_cast<uint32_t>(x), 0, static_cast<uint32_t>(inner), static_cast<uint32_t>(th));
    t_movie.sp = c->x[31];
    t_movie.w = tw;
    t_movie.h = th;
    if (first(kCMovie)) NXLOG_I(kTag, "ultrawide: movie on a %dx%d target: black bars, picture at x %d, %dx%d", tw, th, x, inner, th);
}

// Midhook in front of the tail call: the function's epilogue (0x1904c24..0x1904c4c), the draw as the tail call makes it, then the viewport
// back to the whole target; the draw's registers are what the caller gets.
int hook_movie_draw(::Ctx* c, uint64_t, void*) {
    const MovieCall mc = t_movie;
    t_movie = MovieCall();
    if (!mc.sp || mc.sp != c->x[31]) return 0;
    const uint64_t cmd = rdv<uint64_t>(c->x[19]);
    const uint64_t draw = vfn(cmd, kVfDraw), viewport = vfn(cmd, kVfViewport);
    if (!draw || !viewport) return 0;
    const uint64_t sp = c->x[31];
    c->x[20] = rdv<uint64_t>(sp + 0x50), c->x[19] = rdv<uint64_t>(sp + 0x58);
    c->x[25] = rdv<uint64_t>(sp + 0x20);
    c->x[22] = rdv<uint64_t>(sp + 0x40), c->x[21] = rdv<uint64_t>(sp + 0x48);
    c->x[24] = rdv<uint64_t>(sp + 0x30), c->x[23] = rdv<uint64_t>(sp + 0x38);
    c->x[29] = rdv<uint64_t>(sp + 0x10), c->x[30] = rdv<uint64_t>(sp + 0x18);
    c->x[31] = sp + 0x60;
    c->x[0] = cmd, c->x[1] = 3, c->x[2] = 0, c->x[3] = draw;
    dispatch_call(c, draw);
    call_keep(c, viewport, cmd, 0, 0, static_cast<uint32_t>(mc.w), static_cast<uint32_t>(mc.h));
    return 1;
}


// ---- talk portrait diagnostic: [fefw] portrait_diag (debug, off by default) ---------------------------------------------------------------
// The talk layout's portrait is a Picture pane named "Face" (580x580, bottom left, its left edge on the 16:9 edge) whose texture the game
// swaps at run time for the posed Spine face. To show more of the face on a wide output we need the size of that texture and how the
// picture maps it: this logs, for the first few Face panes Picture::Calculate (kPictureCalc) sees, the pane's size, base position, global
// matrix, parent chain and its raw words past the Pane base, following pointers two levels deep (material -> texture maps -> texture
// info). Logs only; changes nothing. Independent of [fefw] ultrawide (works at 16:9 too).
// Written to portrait_diag.txt in the working folder, not the log: the log's repeat limit drops a call site's lines after the first few
// dozen, which cut the talk portrait's dump in the first test.
FILE* diag_file() {
    static FILE* f = std::fopen("portrait_diag.txt", "w");
    return f;
}
void diag_dump(const char* what, uint64_t a, int words) {
    FILE* f = diag_file();
    if (!f || !a || !mem::is_mapped(a, static_cast<uint64_t>(words) * 8)) return;
    for (int i = 0; i < words; ++i) {
        if (i % 4 == 0) std::fprintf(f, "%s 0x%llx +0x%02x:", what, static_cast<unsigned long long>(a), i * 8);
        std::fprintf(f, " %016llx", static_cast<unsigned long long>(rdv<uint64_t>(a + 8 * i)));
        if (i % 4 == 3 || i == words - 1) std::fputc('\n', f);
    }
    std::fflush(f);
}
bool diag_ptr(uint64_t v) { return v >= 0x10000 && (v & 7) == 0 && mem::is_mapped(v, 0x100); }

// The Picture's texcoord quads and its material's texture maps, texture SRTs and texcoord gens, decoded as read in Picture::Calculate
// (0x595740) and the material setup (0x588df0 / 0x5892e0): the picture holds the texcoord count at +0xf1 and the quads (4 x (u, v), 32
// bytes each) at +0xf8; the material's +0x10 packs the counts (bits 0-1 maps, 2-3 SRTs, 4-5 gens) and +0x18 points at a block of the
// maps (16 bytes each, the TextureInfo pointer at +8), then the SRTs (20 bytes: translate x, y, rotate, scale x, y), then the gens (16
// bytes, the source at +1). The maps' first word (wrap and filter bits) is printed raw.
void diag_material(uint64_t pane) {
    FILE* f = diag_file();
    if (!f) return;
    const unsigned nq = rdv<uint8_t>(pane + 0xf1);
    const uint64_t quads = rdv<uint64_t>(pane + 0xf8);
    std::fprintf(f, "texcoords: capacity %u count %u at 0x%llx\n", rdv<uint8_t>(pane + 0xf0), nq, static_cast<unsigned long long>(quads));
    for (unsigned q = 0; q < nq && q < 4 && quads && mem::is_mapped(quads + 32 * q, 32); ++q) {
        const uint64_t a = quads + 32 * q;
        std::fprintf(f, "  quad %u: (%f %f) (%f %f) (%f %f) (%f %f)\n", q, rdv<float>(a), rdv<float>(a + 4), rdv<float>(a + 8), rdv<float>(a + 12),
                     rdv<float>(a + 16), rdv<float>(a + 20), rdv<float>(a + 24), rdv<float>(a + 28));
    }
    const uint64_t mat = rdv<uint64_t>(pane + 0xd8);
    if (!diag_ptr(mat)) return;
    const uint32_t bits = rdv<uint32_t>(mat + 0x10);
    const unsigned nmap = bits & 3, nsrt = (bits >> 2) & 3, ngen = (bits >> 4) & 3;
    const uint64_t blk = rdv<uint64_t>(mat + 0x18);
    std::fprintf(f, "material 0x%llx (vtable 0x%llx): bits 0x%08x -> %u maps, %u SRTs, %u gens; block 0x%llx\n", static_cast<unsigned long long>(mat),
                 static_cast<unsigned long long>(rdv<uint64_t>(mat) - ws().base), bits, nmap, nsrt, ngen, static_cast<unsigned long long>(blk));
    if (!blk || !mem::is_mapped(blk, 16 * nmap + 20 * nsrt + 16 * ngen + 8)) return;
    for (unsigned i = 0; i < nmap; ++i) {
        const uint64_t m = blk + 16 * i;
        const uint64_t ti = rdv<uint64_t>(m + 8);
        std::fprintf(f, "  texmap %u: word0 0x%016llx, info 0x%llx", i, static_cast<unsigned long long>(rdv<uint64_t>(m)), static_cast<unsigned long long>(ti));
        if (diag_ptr(ti)) std::fprintf(f, " (info words %016llx %016llx %016llx %016llx)", static_cast<unsigned long long>(rdv<uint64_t>(ti)),
                                      static_cast<unsigned long long>(rdv<uint64_t>(ti + 8)), static_cast<unsigned long long>(rdv<uint64_t>(ti + 16)),
                                      static_cast<unsigned long long>(rdv<uint64_t>(ti + 24)));
        std::fputc('\n', f);
    }
    for (unsigned i = 0; i < nsrt; ++i) {
        const uint64_t s = blk + 16 * nmap + 20 * i;
        std::fprintf(f, "  texSRT %u: translate (%f %f) rotate %f scale (%f %f)\n", i, rdv<float>(s), rdv<float>(s + 4), rdv<float>(s + 8),
                     rdv<float>(s + 12), rdv<float>(s + 16));
    }
    for (unsigned i = 0; i < ngen; ++i) {
        const uint64_t g = blk + 16 * nmap + 20 * nsrt + 16 * i;
        std::fprintf(f, "  texgen %u: source %u, words %016llx %016llx\n", i, rdv<uint8_t>(g + 1), static_cast<unsigned long long>(rdv<uint64_t>(g)),
                     static_cast<unsigned long long>(rdv<uint64_t>(g + 8)));
    }
    std::fflush(f);
}

void hook_portrait_diag(::Ctx* c, uint64_t, void*) {
    const uint64_t pane = c->x[19];
    if (!pane || !mem::is_mapped(pane, 0x200)) return;
    const char* n = reinterpret_cast<const char*>(pane + kPaneName);
    if (std::strncmp(n, "Face", 4) != 0) return;
    // Each Face pane is dumped when first seen and once more 2 s later (the game may swap in the Spine texture after the first frame).
    struct Seen {
        uint64_t pane;
        std::chrono::steady_clock::time_point t0;
        bool second;
    };
    static std::mutex mu;
    static std::vector<Seen> seen;
    const auto now = std::chrono::steady_clock::now();
    bool again = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = std::find_if(seen.begin(), seen.end(), [&](const Seen& e) { return e.pane == pane; });
        if (it == seen.end()) {
            if (seen.size() >= 8) return;
            seen.push_back({pane, now, false});
        } else {
            if (it->second || now - it->t0 < std::chrono::seconds(2)) return;
            it->second = again = true;
        }
    }
    char name[25] = {};
    std::memcpy(name, n, 24);
    std::string chain;
    for (uint64_t p = rdv<uint64_t>(pane + kPaneParent), i = 0; p && i < 8 && mem::is_mapped(p, 0xd0); p = rdv<uint64_t>(p + kPaneParent), ++i) {
        char pn[25] = {};
        std::memcpy(pn, reinterpret_cast<const char*>(p + kPaneName), 24);
        chain = std::string(pn) + (chain.empty() ? "" : "/") + chain;
    }
    const uint64_t m = pane + kPaneGlbMtx;
    if (!again) NXLOG_I(kTag, "portrait_diag: pane '%s' at %s/ (0x%llx, vtable 0x%llx): size %.1fx%.1f, base %u, matrix [%.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f]",
            name, chain.c_str(), static_cast<unsigned long long>(pane), static_cast<unsigned long long>(rdv<uint64_t>(pane) - ws().base),
            rdv<float>(pane + kPaneSize), rdv<float>(pane + kPaneSize + 4), rdv<uint8_t>(pane + kPaneBase), rdv<float>(m), rdv<float>(m + 4),
            rdv<float>(m + 8), rdv<float>(m + 0xc), rdv<float>(m + 0x10), rdv<float>(m + 0x14), rdv<float>(m + 0x18), rdv<float>(m + 0x1c));
    if (FILE* f = diag_file()) {
        std::fprintf(f, "\n%spane '%s' at %s/ (0x%llx, vtable 0x%llx): size %.1fx%.1f, base %u, matrix [%f %f %f %f | %f %f %f %f]\n", again ? "2 s later: " : "", name, chain.c_str(),
                     static_cast<unsigned long long>(pane), static_cast<unsigned long long>(rdv<uint64_t>(pane) - ws().base), rdv<float>(pane + kPaneSize),
                     rdv<float>(pane + kPaneSize + 4), rdv<uint8_t>(pane + kPaneBase), rdv<float>(m), rdv<float>(m + 4), rdv<float>(m + 8),
                     rdv<float>(m + 0xc), rdv<float>(m + 0x10), rdv<float>(m + 0x14), rdv<float>(m + 0x18), rdv<float>(m + 0x1c));
        std::fflush(f);
    }
    diag_dump("pane", pane, 64);
    // The Picture's material (+0xd8) holds its texture maps at +0x18: entries of 16 bytes, the second word a TextureInfo pointer (the first
    // test showed the talk face's map 0 swapped for the Spine texture after the first frame). Dump each TextureInfo and what it points to.
    if (const uint64_t mat = rdv<uint64_t>(pane + 0xd8); diag_ptr(mat)) {
        if (const uint64_t maps = rdv<uint64_t>(mat + 0x18); diag_ptr(maps)) {
            for (int t = 0; t < 2; ++t) {
                const uint64_t ti = rdv<uint64_t>(maps + 16 * t + 8);
                if (!diag_ptr(ti)) continue;
                char what[40];
                std::snprintf(what, sizeof what, "texmap %d info ->", t);
                diag_dump(what, ti, 32);
                for (int j = 0; j < 32; ++j) {
                    const uint64_t p2 = rdv<uint64_t>(ti + 8 * j);
                    if (!diag_ptr(p2) || p2 - ws().base < 0x3000000) continue;
                    std::snprintf(what, sizeof what, "  texmap %d info+0x%x ->", t, 8 * j);
                    diag_dump(what, p2, 32);
                }
            }
        }
    }
    diag_material(pane);
    int n1 = 0;
    for (int i = 0; i < 40 && n1 < 10; ++i) {
        const uint64_t p1 = rdv<uint64_t>(pane + 0x60 + 8 * i);
        if (!diag_ptr(p1) || (p1 >= pane && p1 < pane + 0x200) || p1 - ws().base < 0x3000000) continue;   // not the pane itself or the game's own tables
        ++n1;
        char what[32];
        std::snprintf(what, sizeof what, "pane+0x%x ->", 0x60 + 8 * i);
        diag_dump(what, p1, 32);
        int n2 = 0;
        for (int j = 0; j < 32 && n2 < 10; ++j) {
            const uint64_t p2 = rdv<uint64_t>(p1 + 8 * j);
            if (!diag_ptr(p2) || p2 == pane || p2 - ws().base < 0x3000000) continue;
            ++n2;
            std::snprintf(what, sizeof what, "  +0x%x+0x%x ->", 0x60 + 8 * i, 8 * j);
            diag_dump(what, p2, 16);
        }
    }
}

// ---- talk portrait capture diagnostic (also [fefw] portrait_diag) ----------------------------------------------------------------------------
// The Spine capture sizes its texture from the bounds of one slot's attachment (0x19434a0: findSlot by the name at 0x1b254e1, then the world
// vertices, w = trunc((maxX - minX) * [wrapper + 0x360]) and the float size at wrapper + 0x348) and frames it with an ortho box on the
// same bounds every frame (0x1947dd0, vertices re-read into the vector at wrapper + 0x550). This logs, per wrapper (first sight and 2 s
// later), what a wider capture would have to change: the attachment's type and local data, its bone's world transform, the world bounds
// and the wrapper's size fields. The site is the one portrait_smooth uses (0x1947e20 in the wrapper, after the setup call; x19 = the
// wrapper). Offsets as the lifted code reads them: skeleton = [w + 0x60]; its slots vector at +0x30 (size +0x38, data +0x48); a slot's data
// at +8 (name string at +0x10: length +0x18, chars +0x20), bone at +0x10, attachment at +0x58; a bone's a, b, worldX, c, d, worldY at
// +0x78..+0x8c (0x17250..0x172a0); a region attachment's 8 vertex offsets in the vector at +0x48 (size +0x50, data +0x60, 0x1bc10).
constexpr uint64_t kSpineWrapSite = 0x1947e20;
constexpr uint64_t kCaptureSlotName = 0x1b254e1;   // the slot name 0x19434a0 makes a string of (0x1945188) for its findSlot call (0x194519c)
constexpr uint64_t kRttiIs = 0x1c440;           // (rtti, other) -> bool, as 0x19434a0 uses it
constexpr uint64_t kGotRegionRtti = 0x2170350;  // the first type 0x19434a0 tests (4 world points: region)
constexpr uint64_t kGotVertexRtti = 0x2170358;  // the second (world vertices through vtable + 0x20: vertex / mesh)

uint64_t call_ret(::Ctx* c, uint64_t fn, uint64_t a0, uint64_t a1) {
    const ::Ctx saved = *c;
    c->x[0] = a0, c->x[1] = a1;
    dispatch_call(c, fn);
    const uint64_t r = c->x[0];
    *c = saved;
    return r;
}

void diag_floats(FILE* f, const char* what, uint64_t a, int n) {
    if (!mem::is_mapped(a, 4ull * n)) return;
    for (int i = 0; i < n; ++i) {
        if (i % 8 == 0) std::fprintf(f, "%s +0x%02x:", what, i * 4);
        std::fprintf(f, " %g", static_cast<double>(rdv<float>(a + 4 * i)));
        if (i % 8 == 7 || i == n - 1) std::fputc('\n', f);
    }
}

void hook_capture_diag(::Ctx* c, uint64_t, void*) {
    const uint64_t w = c->x[19];
    if (!diag_ptr(w) || !mem::is_mapped(w, 0x580)) return;
    struct Seen {
        uint64_t w;
        std::chrono::steady_clock::time_point t0;
        bool second;
    };
    static std::mutex mu;
    static std::vector<Seen> seen;
    const auto now = std::chrono::steady_clock::now();
    bool again = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = std::find_if(seen.begin(), seen.end(), [&](const Seen& e) { return e.w == w; });
        if (it == seen.end()) {
            if (seen.size() >= 8) return;
            seen.push_back({w, now, false});
        } else {
            if (it->second || now - it->t0 < std::chrono::seconds(2)) return;
            it->second = again = true;
        }
    }
    FILE* f = diag_file();
    if (!f) return;
    const uint64_t base = ws().base;
    std::fprintf(f, "\n%scapture wrapper 0x%llx (vtable 0x%llx): size [+0x348] %g x %g, scale [+0x360] %g, offset factor [+0x368] %g %g\n",
                 again ? "2 s later: " : "", static_cast<unsigned long long>(w), static_cast<unsigned long long>(rdv<uint64_t>(w) - base),
                 static_cast<double>(rdv<float>(w + 0x348)), static_cast<double>(rdv<float>(w + 0x34c)), static_cast<double>(rdv<float>(w + 0x360)),
                 static_cast<double>(rdv<float>(w + 0x368)), static_cast<double>(rdv<float>(w + 0x36c)));
    // the per-frame world vertices (vector at +0x550: count +0x558, data +0x568, 32 bytes each, x and y first)
    {
        const uint64_t n = rdv<uint64_t>(w + 0x558), d = rdv<uint64_t>(w + 0x568);
        if (n > 0 && n < 4096 && diag_ptr(d) && mem::is_mapped(d, 32 * n)) {
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
            for (uint64_t i = 0; i < n; ++i) {
                const float x = rdv<float>(d + 32 * i), y = rdv<float>(d + 32 * i + 4);
                x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
            std::fprintf(f, "frame vertices [+0x550]: %llu, x %g..%g (%g), y %g..%g (%g)\n", static_cast<unsigned long long>(n), static_cast<double>(x0),
                         static_cast<double>(x1), static_cast<double>(x1 - x0), static_cast<double>(y0), static_cast<double>(y1), static_cast<double>(y1 - y0));
            for (uint64_t i = 0; i < n && i < 6; ++i) {
                char what[32];
                std::snprintf(what, sizeof what, "  vertex %llu", static_cast<unsigned long long>(i));
                diag_floats(f, what, d + 32 * i, 8);
            }
        } else {
            std::fprintf(f, "frame vertices [+0x550]: count %llu, data 0x%llx (not read)\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(d));
        }
    }
    // the capture's slot, found as findSlot (0x1efe0) does, by the name the setup passes it (the game's string at 0x1b254e1)
    const uint64_t skel = rdv<uint64_t>(w + 0x60);
    if (!diag_ptr(skel)) {
        std::fprintf(f, "skeleton [+0x60] 0x%llx: not mapped\n", static_cast<unsigned long long>(skel));
        std::fflush(f);
        return;
    }
    const uint64_t nslots = rdv<uint64_t>(skel + 0x38), slots = rdv<uint64_t>(skel + 0x48);
    const char* want = reinterpret_cast<const char*>(base + kCaptureSlotName);
    const uint64_t want_len = mem::is_mapped(base + kCaptureSlotName, 32) ? strnlen(want, 32) : 0;
    uint64_t slot = 0;
    for (uint64_t i = 0; want_len > 0 && want_len < 32 && i < nslots && i < 1024 && diag_ptr(slots) && mem::is_mapped(slots + 8 * i, 8); ++i) {
        const uint64_t s = rdv<uint64_t>(slots + 8 * i);
        const uint64_t sd = diag_ptr(s) ? rdv<uint64_t>(s + 8) : 0;
        if (!diag_ptr(sd) || rdv<uint64_t>(sd + 0x18) != want_len) continue;
        const uint64_t chars = rdv<uint64_t>(sd + 0x20);
        if (chars && mem::is_mapped(chars, want_len) && std::memcmp(reinterpret_cast<const void*>(chars), want, want_len) == 0) {
            slot = s;
            break;
        }
    }
    std::fprintf(f, "skeleton 0x%llx: %llu slots, capture slot 0x%llx\n", static_cast<unsigned long long>(skel), static_cast<unsigned long long>(nslots),
                 static_cast<unsigned long long>(slot));
    if (!slot) {
        std::fflush(f);
        return;
    }
    const uint64_t bone = rdv<uint64_t>(slot + 0x10);
    float ba = 1, bb = 0, bc = 0, bd = 1, bx = 0, by = 0;
    if (diag_ptr(bone) && mem::is_mapped(bone, 0x90)) {
        ba = rdv<float>(bone + 0x78), bb = rdv<float>(bone + 0x7c), bx = rdv<float>(bone + 0x80);
        bc = rdv<float>(bone + 0x84), bd = rdv<float>(bone + 0x88), by = rdv<float>(bone + 0x8c);
        std::fprintf(f, "bone 0x%llx: a %g b %g c %g d %g worldX %g worldY %g (det %g: %s)\n", static_cast<unsigned long long>(bone), static_cast<double>(ba),
                     static_cast<double>(bb), static_cast<double>(bc), static_cast<double>(bd), static_cast<double>(bx), static_cast<double>(by),
                     static_cast<double>(ba * bd - bb * bc), ba * bd - bb * bc < 0 ? "flipped" : "not flipped");
        diag_floats(f, "  bone floats from +0x20", bone + 0x20, 24);
    }
    const uint64_t att = rdv<uint64_t>(slot + 0x58);
    if (!diag_ptr(att)) {
        std::fprintf(f, "attachment [+0x58] 0x%llx: none\n", static_cast<unsigned long long>(att));
        std::fflush(f);
        return;
    }
    const uint64_t get_rtti = vfn(att, 0x10);
    const uint64_t rtti = get_rtti && fn_lookup(get_rtti) ? call_ret(c, get_rtti, att, 0) : 0;
    const bool can_test = rtti && fn_lookup(base + kRttiIs);
    const bool region = can_test && (call_ret(c, base + kRttiIs, rtti, rdv<uint64_t>(base + kGotRegionRtti)) & 1);
    const bool vertex = can_test && !region && (call_ret(c, base + kRttiIs, rtti, rdv<uint64_t>(base + kGotVertexRtti)) & 1);
    std::string aname;
    {
        const uint64_t len = rdv<uint64_t>(att + 0x10), chars = rdv<uint64_t>(att + 0x18);
        if (len > 0 && len < 64 && chars && mem::is_mapped(chars, len)) aname.assign(reinterpret_cast<const char*>(chars), len);
    }
    std::fprintf(f, "attachment 0x%llx (vtable 0x%llx, getRTTI 0x%llx, rtti 0x%llx): %s, name '%s'\n", static_cast<unsigned long long>(att),
                 static_cast<unsigned long long>(rdv<uint64_t>(att) - base), static_cast<unsigned long long>(get_rtti ? get_rtti - base : 0),
                 static_cast<unsigned long long>(rtti), region ? "region" : vertex ? "vertex (mesh)" : "unknown type", aname.c_str());
    diag_floats(f, "  attachment floats", att, 64);
    if (region) {
        const uint64_t n = rdv<uint64_t>(att + 0x50), d = rdv<uint64_t>(att + 0x60);
        if (n >= 8 && diag_ptr(d)) {
            float lx0 = 1e30f, lx1 = -1e30f, ly0 = 1e30f, ly1 = -1e30f, wx0 = 1e30f, wx1 = -1e30f, wy0 = 1e30f, wy1 = -1e30f;
            for (int i = 0; i < 4; ++i) {
                const float x = rdv<float>(d + 8 * i), y = rdv<float>(d + 8 * i + 4);
                const float X = x * ba + y * bb + bx, Y = x * bc + y * bd + by;
                std::fprintf(f, "  corner %d: local (%g %g) world (%g %g)\n", i, static_cast<double>(x), static_cast<double>(y), static_cast<double>(X),
                             static_cast<double>(Y));
                lx0 = std::min(lx0, x), lx1 = std::max(lx1, x), ly0 = std::min(ly0, y), ly1 = std::max(ly1, y);
                wx0 = std::min(wx0, X), wx1 = std::max(wx1, X), wy0 = std::min(wy0, Y), wy1 = std::max(wy1, Y);
            }
            std::fprintf(f, "  region local x %g..%g y %g..%g; world x %g..%g (%g) y %g..%g (%g)\n", static_cast<double>(lx0), static_cast<double>(lx1),
                         static_cast<double>(ly0), static_cast<double>(ly1), static_cast<double>(wx0), static_cast<double>(wx1), static_cast<double>(wx1 - wx0),
                         static_cast<double>(wy0), static_cast<double>(wy1), static_cast<double>(wy1 - wy0));
        } else {
            std::fprintf(f, "  region offsets [+0x48]: size %llu data 0x%llx (not read)\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(d));
        }
    } else {
        // vectors in the attachment (vtable, size, capacity, data): the mesh's vertices are among them; even ones as (x, y) pairs
        for (uint64_t o = 0x8; o + 0x20 <= 0x180 && mem::is_mapped(att + o, 0x20); o += 8) {
            const uint64_t n = rdv<uint64_t>(att + o + 8), cap = rdv<uint64_t>(att + o + 16), d = rdv<uint64_t>(att + o + 24);
            if (!diag_ptr(rdv<uint64_t>(att + o)) || n == 0 || n > cap || cap > 100000 || !diag_ptr(d) || !mem::is_mapped(d, 4 * n)) continue;
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
            for (uint64_t i = 0; i + 1 < n; i += 2) {
                const float x = rdv<float>(d + 4 * i), y = rdv<float>(d + 4 * i + 4);
                x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
            std::fprintf(f, "  vector at +0x%llx: size %llu; as float pairs x %g..%g y %g..%g\n", static_cast<unsigned long long>(o),
                         static_cast<unsigned long long>(n), static_cast<double>(x0), static_cast<double>(x1), static_cast<double>(y0), static_cast<double>(y1));
            diag_floats(f, "    first", d, static_cast<int>(std::min<uint64_t>(n, 16)));
        }
    }
    std::fflush(f);
    NXLOG_I(kTag, "portrait_diag: capture wrapper 0x%llx: size %g x %g, capture attachment %s (portrait_diag.txt)", static_cast<unsigned long long>(w),
            static_cast<double>(rdv<float>(w + 0x348)), static_cast<double>(rdv<float>(w + 0x34c)), region ? "region" : vertex ? "mesh" : "unknown");
}

// ---- talk portrait shown wider: [fefw] portrait_full (on with ultrawide by default) -----------------------------------------------------------------
// The talk portrait is a Spine skeleton drawn into a texture that the talk layout's Face picture (580x580 layout pixels, left edge on the
// 16:9 edge) shows; on a wide output the art left of that square is cut although the screen has room. N layout pixels are added on the left:
//   capture  the wrapper's setup (0x19434a0) sizes the texture from the bounds of one region attachment (its slot is found by the name at
//            0x1b254e1): w = trunc(width * scale), the scale coming from the talk code (0x1806ce0, not from the attachment); the per-frame
//            ortho box, viewport, draw-back quad and bounds (0x1947dd0 via 0x194acc0) follow the same attachment's corners. So the region's
//            left corners are moved left by D = N * width / 580 skeleton units (580 layout pixels show the whole width), and the texture,
//            the box and the quad all grow with the same pixel scale. The edit is made in the region's getRTTI (0x1b450, called through the
//            vtable, so the function table wrap sees it) right before each read of the corners: from the setup's type test (return
//            address 0x1945218, the corners read at 0x194529c; x19 = the wrapper) and from the per-frame read 0x194acc0 (return address
//            0x194ad40; x19 = the wrapper + 0x550, its vector). The attachment belongs to the skeleton's data and may be shared, so the
//            corners are set per call: widened for a talk wrapper (its build callback at [[wrapper + 8] + 0x78], the copy 0x1032980 makes
//            of the talk parameters, has the vtable 0x214e580 that the talk code 0x1806bc0 gives it), as the game made them for any other
//            wrapper (the save-slot captures, 0x113a900). Only the setup call of a talk wrapper makes a new edit.
//   picture  the Face pane (under N_Face, 580x580) gets size N + 580 and its left edge N further left once its texture map 0 holds a capture
//            texture (TextureInfo vtable 0x203f6b0) that much wider than high, so it never stretches an unwidened capture. All its maps
//            share one 0..1 texcoord quad, so the other maps (1: the face mask, 2: a pattern tiled 3x) get their texture SRT changed to
//            keep their size and place on the old 580 square: scale.x * s and translate.x + scale.x * (1 - s) / 2 with s = (580 + N) / 580
//            (the material setup 0x5892e0 makes u' = 0.5 + scale.x * (u - 0.5) + translate.x). The mask is clamped, so the new strip takes
//            its left column. The SRTs are kept as the game's values plus ours: when the game writes its own (an animation) they are
//            taken again, never compounded. The left edge is moved in the model-view the picture draws with, every frame.
// N is capped at the margin [fefw] ultrawide leaves on the left (960 * (k - 1) layout pixels); at 16:9 or with ultrawide off nothing is
// hooked.
constexpr uint64_t kRegionGetRtti = 0x1b450;       // the region attachment's getRTTI (vtable 0x1f8e3b8 + 0x10)
constexpr uint64_t kSetupRttiRet = 0x1945218;      // its return address in the setup 0x19434a0 (x0 = the attachment, x19 = the wrapper, x24 = the slot)
constexpr uint64_t kFrameRttiRet = 0x194ad40;      // ... and in the per-frame corner read 0x194acc0 (x19 = the wrapper + 0x550)
constexpr uint64_t kWrapperVt = 0x214de98;         // the capture wrapper's vtable (talk and save-slot alike)
constexpr uint64_t kTalkCallbackVt = 0x214e580;    // the talk build callback's vtable as its objects hold it
constexpr uint64_t kCaptureInfoVt = 0x203f6b0;     // the TextureInfo of a capture texture: u16 width, height at +0x10
constexpr uint64_t kRegionOffsets = 0x60;          // the region's 4 corners (x, y), bone-local, as 0x1bc10 reads them (count at +0x50)
constexpr uint64_t kBoneA = 0x78;                  // bone world transform a, b, worldX, c, d (0x17250 .. 0x17280)

struct Full {
    float n = 0.0f;            // layout pixels added on the left
    GuestFn rtti_orig = nullptr;
    bool wrapped = false;
    std::atomic<bool> tried{false};   // the wrap was attempted (full_try_wrap)
    uint32_t hook = 0;
    std::mutex mu;
    struct Region {
        uint64_t att;
        float from[4];         // the corners' x as the game made them
        float to[4];           // and as we set them for a talk wrapper
    };
    std::vector<Region> regions;
    struct Value {             // a value the game owns that we change: the game's own and ours
        float game = 0, ours = 0;
        bool set = false;
        // the value to write now: the game's (taken again whenever the current one is not ours) with f applied
        template <class F> float next(float cur, F f) {
            if (!(set && cur == ours)) game = cur;
            ours = f(game);
            set = true;
            return ours;
        }
    };
    struct Pane {
        uint64_t pane;
        Value sx[3], ux[3];    // maps 1, 2: SRT scale.x, translate.x
    };
    std::vector<Pane> panes;
    std::atomic<int> logged_capture{0}, logged_pane{0};
};
Full& fl() {
    static Full f;
    return f;
}

// Sets the region's corners for a read by wrapper w: widened (the left ones moved D units further left along the bone's x axis) for a talk
// wrapper, as the game made them for any other. A new edit is made only with the slot (the setup's call).
void full_set_region(uint64_t att, uint64_t slot, uint64_t w, bool talk) {
    Full& F = fl();
    const uint64_t d = rdv<uint64_t>(att + kRegionOffsets);
    if (rdv<uint64_t>(att + 0x50) != 8 || !diag_ptr(d)) return;
    float x[4];
    for (int i = 0; i < 4; ++i) x[i] = rdv<float>(d + 8 * i);
    std::lock_guard<std::mutex> lk(F.mu);
    auto it = std::find_if(F.regions.begin(), F.regions.end(), [&](const Full::Region& e) { return e.att == att; });
    if (it != F.regions.end()) {
        const bool is_to = std::memcmp(x, it->to, sizeof x) == 0, is_from = std::memcmp(x, it->from, sizeof x) == 0;
        if (is_to || is_from) {
            const float* want = talk ? it->to : it->from;
            if (std::memcmp(x, want, sizeof x) != 0)
                for (int i = 0; i < 4; ++i) wrv<float>(d + 8 * i, want[i]);
            return;
        }
        it->att = 0;   // another attachment at this address: forget the old one
    }
    if (!talk || !diag_ptr(slot)) return;
    const uint64_t bone = rdv<uint64_t>(slot + 0x10);
    if (!diag_ptr(bone)) return;
    const float a = rdv<float>(bone + kBoneA), b = rdv<float>(bone + kBoneA + 4), cc = rdv<float>(bone + kBoneA + 12);
    if (!(std::fabs(a) > 1e-3f) || std::fabs(b) > 1e-3f * std::fabs(a) || std::fabs(cc) > 1e-3f * std::fabs(a)) return;   // rotated: left alone
    float lo = x[0], hi = x[0];
    for (float v : x) lo = std::min(lo, v), hi = std::max(hi, v);
    int nlo = 0, nhi = 0;
    for (float v : x) nlo += v == lo, nhi += v == hi;
    if (nlo != 2 || nhi != 2) return;   // not an axis-aligned quad
    const float width = (hi - lo) * std::fabs(a);   // world units
    if (!(width > 1.0f)) return;
    const float dl = F.n * width / 580.0f / std::fabs(a);   // bone-local units
    Full::Region r{att, {}, {}};
    for (int i = 0; i < 4; ++i) {
        r.from[i] = x[i];
        r.to[i] = x[i];
        if (a > 0 && x[i] == lo) r.to[i] = lo - dl;    // left in the world = low local x
        if (a < 0 && x[i] == hi) r.to[i] = hi + dl;    // mirrored bone: high local x
    }
    for (int i = 0; i < 4; ++i) wrv<float>(d + 8 * i, r.to[i]);
    auto free_it = std::find_if(F.regions.begin(), F.regions.end(), [](const Full::Region& e) { return e.att == 0; });
    if (free_it != F.regions.end()) *free_it = r;
    else if (F.regions.size() < 64) F.regions.push_back(r);
    if (F.logged_capture.fetch_add(1) < 6) {
        const float s = mem::is_mapped(w + 0x360, 4) ? rdv<float>(w + 0x360) : 0.0f;
        NXLOG_I(kTag, "portrait_full: talk capture 0x%llx: region 0x%llx %.1f units wide + %.1f on the left, texture about %d px wide at scale %.4f "
                      "(was %d)", static_cast<unsigned long long>(w), static_cast<unsigned long long>(att), static_cast<double>(width),
                static_cast<double>(dl * std::fabs(a)), static_cast<int>((width + dl * std::fabs(a)) * s), static_cast<double>(s),
                static_cast<int>(width * s));
    }
}

void full_rtti_wrap(::Ctx* c) {
    Full& F = fl();
    const uint64_t base = ws().base;
    const uint64_t lr = c->x[30], att = c->x[0];
    const bool setup = lr == base + kSetupRttiRet;
    if ((setup || lr == base + kFrameRttiRet) && diag_ptr(att)) {
        const uint64_t w = setup ? c->x[19] : c->x[19] - 0x550;
        if (diag_ptr(w) && mem::is_mapped(w, 0x580) && rdv<uint64_t>(w) == base + kWrapperVt) {
            const uint64_t cmd = rdv<uint64_t>(w + 8);
            const uint64_t cb = diag_ptr(cmd) ? rdv<uint64_t>(cmd + 0x78) : 0;
            const bool talk = diag_ptr(cb) && rdv<uint64_t>(cb) == base + kTalkCallbackVt;
            full_set_region(att, setup ? c->x[24] : 0, w, talk);
        }
    }
    F.rtti_orig(c);
}

// The texture size a capture's TextureInfo holds (u16 w, h at +0x10), or false.
bool capture_size(uint64_t info, int* w, int* h) {
    if (!diag_ptr(info) || rdv<uint64_t>(info) != ws().base + kCaptureInfoVt) return false;
    *w = rdv<uint16_t>(info + 0x10);
    *h = rdv<uint16_t>(info + 0x12);
    return *w > 0 && *h > 0;
}

// Wraps the region's getRTTI through the function table, once main's functions are in it (the first picture hook call, on the game's thread).
void full_try_wrap() {
    Full& F = fl();
    if (F.tried.load(std::memory_order_relaxed) || F.tried.exchange(true)) return;
    const uint64_t at = ws().base + kRegionGetRtti;
    if (!(F.rtti_orig = fn_lookup(at))) {
        NXLOG_W(kTag, "[fefw] portrait_full: the function 0x%llx is not in this build: the capture is not widened, so the picture is not either",
                static_cast<unsigned long long>(kRegionGetRtti));
        return;
    }
    fn_register(at, &full_rtti_wrap);
    F.wrapped = true;
    NXLOG_I(kTag, "portrait_full: the talk capture's region is widened through 0x%llx (function table)", static_cast<unsigned long long>(kRegionGetRtti));
}

void hook_portrait_full(::Ctx* c, uint64_t, void*) {
    Full& F = fl();
    full_try_wrap();    const uint64_t pane = c->x[19];
    if (!pane || !mem::is_mapped(pane, 0x100) || !pane_named(pane, "Face")) return;
    const float pw = rdv<float>(pane + kPaneSize), ph = rdv<float>(pane + kPaneSize + 4);
    const float wide_w = 580.0f + F.n;
    if (ph != 580.0f || (pw != 580.0f && pw != wide_w)) return;
    const uint64_t parent = rdv<uint64_t>(pane + kPaneParent);
    if (!parent || !mem::is_mapped(parent, 0xd0) || !pane_named(parent, "N_Face")) return;
    const uint64_t mat = rdv<uint64_t>(pane + 0xd8);
    if (!diag_ptr(mat)) return;
    const uint32_t bits = rdv<uint32_t>(mat + 0x10);
    const unsigned nmap = bits & 3, nsrt = (bits >> 2) & 3;
    const uint64_t blk = rdv<uint64_t>(mat + 0x18);
    if (nmap == 0 || !blk || !mem::is_mapped(blk, 16 * nmap + 20 * nsrt)) return;
    // widen only for a capture texture that is wide enough for the wider pane (within 1 %)
    int tw = 0, th = 0;
    const float s = wide_w / 580.0f;
    const bool want = capture_size(rdv<uint64_t>(blk + 8), &tw, &th) && std::fabs(static_cast<float>(tw) / th - s) < 0.01f * s;
    std::lock_guard<std::mutex> lk(F.mu);
    auto it = std::find_if(F.panes.begin(), F.panes.end(), [&](const Full::Pane& e) { return e.pane == pane; });
    if (it == F.panes.end()) {
        if (!want) return;
        if (F.panes.size() >= 16) F.panes.erase(F.panes.begin());
        F.panes.push_back(Full::Pane{pane, {}, {}});
        it = F.panes.end() - 1;
    }
    Full::Pane& P = *it;
    // the left edge moves N to the left whatever the pane's horizontal base (bits 0-1: 0 centre, 1 left, 2 right)
    const int hpos = rdv<uint8_t>(pane + kPaneBase) & 3;
    const float shift = want ? -F.n * (hpos == 1 ? 1.0f : hpos == 0 ? 0.5f : 0.0f) : 0.0f;
    wrv<float>(pane + kPaneSize, want ? wide_w : 580.0f);
    // the shift goes into this frame's model-view (the hook runs after LoadMtx put the pane's global matrix there), every frame, as the
    // backdrop hook does: a translation written into the pane is not picked up (its global matrix is only rebuilt when the game marks it)
    const uint64_t mv = c->x[20] + kDrawModelView;
    if (shift != 0.0f && mem::is_mapped(mv, 48)) wrv<float>(mv + 0xc, rdv<float>(mv + 0xc) + shift * rdv<float>(mv));
    // maps 1, 2 keep their size and place on the 580 square
    for (unsigned i = 1; i < nsrt && i < 3; ++i) {
        const uint64_t srt = blk + 16 * nmap + 20 * i;
        const float nsx = P.sx[i].next(rdv<float>(srt + 12), [&](float g) { return want ? g * s : g; });
        const float game_sx = P.sx[i].game;
        const float ntx = P.ux[i].next(rdv<float>(srt), [&](float g) { return want ? g + game_sx * (1.0f - s) * 0.5f : g; });
        wrv<float>(srt + 12, nsx);
        wrv<float>(srt, ntx);
    }
    if (want && pw != wide_w && F.logged_pane.fetch_add(1) < 6)
        NXLOG_I(kTag, "portrait_full: talk Face pane 0x%llx 580 -> %.0f wide (%.0f added on the left) for a %dx%d capture; maps 1..%u kept on the "
                      "580 square", static_cast<unsigned long long>(pane), static_cast<double>(wide_w), static_cast<double>(F.n), tw, th,
                nsrt > 1 ? nsrt - 1 : 0);
}
}  // namespace

std::string wide_mode() {
    static const std::string mode = [] {   // read at start
        std::string m = config_get_str("fefw", "ultrawide", "auto");
        for (char& ch : m) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (m == "0" || m == "false" || m == "no") m = "off";
        if (m == "1" || m == "true" || m == "yes" || m == "on") m = "auto";
        if (m != "off" && m != "auto") {
            NXLOG_W(kTag, "[fefw] ultrawide = %s is not known: auto", m.c_str());
            m = "auto";
        }
        return m;
    }();
    return mode;
}

bool wide_aspect(int w, int h) { return w > 0 && h > 0 && static_cast<double>(w) * 9.0 > static_cast<double>(h) * 16.0 * 1.01; }

void wide_install(uint64_t base, int out_w, int out_h) {
    Wide& w = ws();
    if (w.active || !wide_aspect(out_w, out_h)) return;
    w.base = base;
    w.out_w = out_w;
    w.out_h = out_h;
    w.k = static_cast<float>(static_cast<double>(out_w) * 9.0 / (static_cast<double>(out_h) * 16.0));
    w.inv_k = 1.0f / w.k;
    w.ui_scale = fbits(static_cast<float>(1.0 / (960.0 * static_cast<double>(w.k))));
    w.cam_aspect_num = static_cast<float>(9.0 * out_w / out_h);
    w.active = true;
    // [fefw] ultrawide_skip (debug): a comma-separated list of hook groups to leave out: camera, ui, backdrop, scissor, markers, fx, fxclip,
    // movie, statgraph, maproutes
    std::string skip = "," + config_get_str("fefw", "ultrawide_skip", "") + ",";
    skip.erase(std::remove(skip.begin(), skip.end(), ' '), skip.end());
    auto on = [&](const char* g) { return skip.find(std::string(",") + g + ",") == std::string::npos; };
    auto add = [&](uint64_t off, InlineHookFn fn) { w.hooks.push_back(hook_add_inline(base + off, fn)); };
    if (on("camera")) add(kCameraUpdate, &hook_camera);
    if (on("ui")) add(kProjSet, &hook_projection);
    if (on("backdrop")) {
        add(kPictureCalc, &hook_picture_calc);
    }
    if (on("scissor")) add(kScissor, &hook_scissor);
    if (on("markers")) {
        for (uint64_t off : kMarkersS1) add(off, &hook_marker_s1);
        add(kMarkerS2, &hook_marker_s2);
        add(kEdgeMarker, &hook_edge_marker);
        add(kSpotCull, &hook_spot_cull);
        add(kSpotCull2, &hook_spot_cull2);
        for (uint64_t off : kRouteXTests) add(off, &hook_spot_cull2);   // the same squeeze of s0 for the two compares
        add(kRouteBounds, &hook_route_bounds);
    }
    if (on("statgraph")) add(kStatGraph, &hook_stat_graph);
    w.map_diag = config_get_bool("fefw", "ultrawide_map_diag", false);
    if (on("maproutes")) {
        add(kDotsStart, &hook_dots_start);
        add(kDotsEnd, &hook_dots_end);
        add(kLinesStart, &hook_lines_start);
        add(kLinesEnd, &hook_lines_end);
    }
    if (on("fx")) add(kFxOrtho, &hook_fx_ortho);
    if (on("fx") && on("fxclip")) {
        add(kFxScissor1, &hook_fx_scissor);
        add(kFxScissor2, &hook_fx_scissor);
        add(kFxEnd, &hook_fx_end);
    }
    if (on("movie")) {
        add(kMovieTarget, &hook_movie_target);
        w.hooks.push_back(hook_add_mid(base + kMovieDraw, &hook_movie_draw));
    }
    NXLOG_I(kTag, "ultrawide: output %dx%d (%.3f:1, %.4fx 16:9): wider camera, UI / movies / 2D effects in the centred %dx%d, %zu hooks "
                  "(sites after Kompas9's ultrawide patch)",
            out_w, out_h, static_cast<double>(out_w) / out_h, w.k, static_cast<int>(std::lround(out_h * 16.0 / 9.0)), out_h, w.hooks.size());
}

void portrait_install(uint64_t base) {
    // [fefw] portrait_full: auto (default) = the whole margin left of the 16:9 picture whenever [fefw] ultrawide is active on a wide
    // output; off = never; N = at most N layout pixels
    std::string mode = config_get_str("fefw", "portrait_full", "auto");
    for (char& ch : mode) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    int want = 0;
    if (mode == "auto" || mode == "on" || mode == "true" || mode == "yes" || mode == "1") {
        want = 1 << 20;   // capped at the margin below
    } else if (mode != "off" && mode != "false" && mode != "no" && mode != "0") {
        want = std::atoi(mode.c_str());
        if (want <= 0) {
            NXLOG_W(kTag, "[fefw] portrait_full = %s is not known: auto", mode.c_str());
            want = 1 << 20;
        }
    }
    if (want > 0) {
        const Wide& w = ws();
        const int cap = w.active ? static_cast<int>(std::floor(960.0 * (static_cast<double>(w.k) - 1.0))) : 0;
        const int n = std::min(want, cap);
        if (n <= 0) {
            NXLOG_I(kTag, "[fefw] portrait_full = %s: no margin left of the 16:9 picture (%s): off", mode.c_str(),
                    w.active ? "too narrow" : "the output is 16:9 or [fefw] ultrawide is off");
        } else {
            // the function table is filled when main is loaded, after this runs: the getRTTI wrap is made by the picture hook's first call
            ws().base = base;
            fl().n = static_cast<float>(n);
            fl().hook = hook_add_inline(base + kPictureCalc, &hook_portrait_full);
            NXLOG_I(kTag, "[fefw] portrait_full = %s: talk portraits show %d layout pixels more on the left (capped at the %d of the ultrawide margin)",
                    mode.c_str(), n, cap);
        }
    }
    if (!config_get_bool("fefw", "portrait_diag", false)) return;
    ws().base = base;   // for the vtable offsets in the log (wide_install sets the same value)
    hook_add_inline(base + kPictureCalc, &hook_portrait_diag);
    hook_add_inline(base + kSpineWrapSite, &hook_capture_diag);
    NXLOG_I(kTag, "[fefw] portrait_diag = 1: logging the talk portrait's Face pane (first 6) at Picture::Calculate and its Spine capture (site 0x%llx)",
            static_cast<unsigned long long>(kSpineWrapSite));
}

void wide_remove() {
    Wide& w = ws();
    for (uint32_t id : w.hooks)
        if (id) hook_remove(id);
    w.hooks.clear();
    w.active = false;
    Full& F = fl();   // [fefw] portrait_full
    if (F.hook) hook_remove(F.hook), F.hook = 0;
    if (F.wrapped) fn_register(w.base + kRegionGetRtti, F.rtti_orig), F.wrapped = false;   // rtti_orig stays for a call already in the wrap
    F.tried = false;
}

WideInfo wide_info() {
    const Wide& w = ws();
    WideInfo i;
    i.active = w.active;
    i.out_w = w.out_w;
    i.out_h = w.out_h;
    i.k = w.k;
    for (int n = 0; n < kCCount; ++n) {
        i.counts[n] = w.count[n].load(std::memory_order_relaxed);
        i.names[n] = kCounterNames[n];
    }
    return i;
}

}  // namespace nxrt::games::ObeliskChamber
