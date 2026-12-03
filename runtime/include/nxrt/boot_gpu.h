// SPDX-License-Identifier: GPL-3.0-or-later
// [boot] gpu_thread (C1, a shorter start): the graphics device, the renderer and the NVN back end are made on their own thread while the
// main thread loads and links the game's modules and the game starts. Everything that needs them waits here first: the NVN entry points
// (nvnBootstrapLoader, nvnDeviceGetProcAddress) and the Switch 2 graphics and display HLEs (core/switch2.cpp). The game's start-up
// before its first graphics call (module loading, rtld, the game's own set-up) then runs at the same time as the device's creation.
// Off (the default), nothing is set and boot_gpu_wait() costs one atomic load.
#pragma once

namespace nxrt {

using BootGpuWaitFn = void (*)();
void boot_gpu_set_wait(BootGpuWaitFn fn);   // the host's wait (game-build: joins the device thread); null clears it
void boot_gpu_wait();                       // returns at once unless a wait is set; then the host's wait runs (it may block)

}  // namespace nxrt
