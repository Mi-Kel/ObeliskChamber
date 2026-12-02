// SPDX-License-Identifier: GPL-3.0-or-later
// S38: how much video memory the device-local pool copies ([nvn] pool_mirror) may take. Pure, so the tests can call it.
#pragma once

#include <algorithm>
#include <cstdint>

namespace nxrt::nvn {

struct MirrorCap {
    uint64_t bytes = 0;     // most bytes the copies may take in all (0: no copies)
    const char* why = "";   // for the log line
};

constexpr uint64_t kMirrorCapMax = 2048ull << 20;      // the default cap on a large card
constexpr uint64_t kMirrorMinVram = 4ull << 30;        // from this much video memory the cap is a quarter of it
// "4 GB" cards report a little under 4 GiB (an RTX 3050 Laptop: 3871 MiB). Without copies every draw reads its vertices, indices and
// uniforms from host memory over PCIe, which made the GPU about 4x slower (#265: 20 fps at a 30 fps target, 30 fps with 512 MiB of
// copies, 420 MiB used, video memory 2.46 of a 3.21 GiB budget). So cards from 3 GiB get a small fixed cap; the pressure rule
// ([nvn] pool_mirror_pressure_percent) still stops new copies when video memory fills.
constexpr uint64_t kMirrorSmallMinVram = 3ull << 30;   // below this much video memory there are no copies by default
constexpr uint64_t kMirrorSmallCap = 512ull << 20;     // the cap from kMirrorSmallMinVram up to kMirrorMinVram

// vram_bytes: the largest device-local heap (0 when unknown). explicit_mb >= 0: [nvn] pool_mirror_mb was set in the ini or the
// environment, and that value wins; -1: not set, the cap follows the card: min(2048 MiB, a quarter of the heap) from 4 GiB, 512 MiB
// from 3 GiB, none below 3 GiB.
// shared_memory: an integrated GPU or APU, whose "video memory" is system RAM; the copies would only cost RAM there, so none by default.
inline MirrorCap mirror_cap(uint64_t vram_bytes, int64_t explicit_mb, bool shared_memory = false) {
    if (explicit_mb >= 0) return {static_cast<uint64_t>(explicit_mb) << 20, "[nvn] pool_mirror_mb"};
    if (shared_memory) return {0, "integrated GPU (shares system memory)"};
    if (vram_bytes < kMirrorSmallMinVram) return {0, "under 3 GiB of video memory"};
    if (vram_bytes < kMirrorMinVram) return {kMirrorSmallCap, "512 MiB for a card with 3 to 4 GiB of video memory"};
    return {std::min(kMirrorCapMax, vram_bytes / 4), vram_bytes / 4 < kMirrorCapMax ? "a quarter of the video memory" : "2048 MiB"};
}

}  // namespace nxrt::nvn
