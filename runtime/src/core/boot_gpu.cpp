// SPDX-License-Identifier: GPL-3.0-or-later
// [boot] gpu_thread: the wait every graphics entry point takes first (nxrt/boot_gpu.h).
#include "nxrt/boot_gpu.h"

#include <atomic>

namespace nxrt {
namespace {
std::atomic<BootGpuWaitFn> g_wait{nullptr};
}

void boot_gpu_set_wait(BootGpuWaitFn fn) { g_wait.store(fn, std::memory_order_release); }

void boot_gpu_wait() {
    if (const BootGpuWaitFn fn = g_wait.load(std::memory_order_acquire)) fn();
}

}  // namespace nxrt
