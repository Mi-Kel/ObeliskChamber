# Developer and diagnostic settings

Keys for logging, profiling, measuring, debugging and testing the runtime. Players never need them: the full player and tuning reference is [CONFIG.md](CONFIG.md), the day-to-day guide [docs/SETTINGS_GUIDE.md](../../docs/SETTINGS_GUIDE.md). The ini and environment rules are the same as in CONFIG.md, and the rows here count as known keys for the start-up check of unknown keys.

## Topics

- [Logs, hitch reports and the watchdog](#logs-hitch-reports-and-the-watchdog) (39)
- [Profiling and GPU timing](#profiling-and-gpu-timing) (18)
- [Measurement switches](#measurement-switches) (10)
- [Frame traces, dumps and picture debugging](#frame-traces-dumps-and-picture-debugging) (53)
- [Test aids and fault injection](#test-aids-and-fault-injection) (26)
- [Bring-up and console emulation internals](#bring-up-and-console-emulation-internals) (10)
- [Not used by Fortune's Weave](#not-used-by-fortunes-weave) (17)
- [Test tooling keys (`[test]`)](#test-tooling-keys-test-work-area-s5)
- [Inherited `controls.ini` sections not used by Fortune's Weave](#inherited-controlsini-sections-not-used-by-fortunes-weave)
- [Sample nxrt.ini (runtime defaults, partial)](#sample-nxrtini-runtime-defaults-partial)

## Logs, hitch reports and the watchdog

What the log writes, the hitch monitor and freeze reports. Players only need `[log]` (in the master reference).

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `audio` | `stats_interval` | `10` | `NXRT_AUDIO_STATS_INTERVAL` | `src/services/audio_sink.cpp` | Seconds between the periodic sink stats lines in the log (queue depth average and min..max in ms, underruns, drops, frames/s the game delivered). `0`: off. |
| `diag` | `boot_timeline` | `true` | `NXRT_DIAG_BOOT_TIMELINE` | `src/diag/boot_timeline.cpp` | M4: at the first presented frame, one `boot: timeline` line gives the start's moments in seconds since the log began, each with the step before it, and names the longest step: Streamline, the Vulkan instance and device, the swapchain, the NVN back end, the shader pack read, the RomFS with its mods, the game's first frame update, the first frame. For C1 (a shorter start). `false`: no line. Read once. |
| `diag` | `census_heaps` | `false` | `NXRT_DIAG_CENSUS_HEAPS` | `src/gfx/nvn/nvn_gpu_texture.cpp` | The load census's "RAM outside the heap" line also sums the process heaps (HeapSummary). That walks each heap under its lock, and every new / malloc of the game's threads on it waits meanwhile, so it is off: measurement only. Read once. |
| `diag` | `dispatch_ring` | `64` | `NXRT_DIAG_DISPATCH_RING` | `src/diag/gpu_diag.cpp` | How many of the render thread's last compute dispatches (1 to 64; 0 leaves the section out) device-lost reports and freeze dumps list: the compute shader (or the one that was missing), the submission, the size or the indirect arguments' address, the full barriers recorded since the dispatch before and the bindings. Always recorded, without allocating. Beside it, those reports and the crash report give the first Vulkan call that failed, and apart from it the first that lost the device (an earlier out-of-memory error does not hide it). From fefw-recomp #100. Read when a report is written. |
| `diag` | `fault_watch` | `false` | `NXRT_DIAG_FAULT_WATCH` | `src/diag/fault_watch.cpp` | Splits the process' page faults (Windows' working-set watch: the faulting address and instruction of each fault that adds a page) into hitch counters that the hitch lines and the `load` lines show. By address: `pf_heap` (the guest heap), `pf_pool` (alias views: NVN memory pools, shared memory), `pf_stack` (guest stacks, TLS, kernel-owned memory), `pf_image` (the game's and the SDK's module images), `pf_host` (everything else: our allocations, staging, driver memory). By code: `pf_by_exe` (the lifted game and our runtime), `pf_by_driver` (GPU driver, Vulkan loader), `pf_by_system` (ntdll, kernel32, the C runtime), `pf_by_kernel` (kernel mode, such as file reads into user buffers), `pf_by_other`. `pf_seen` counts the faults recorded and `pf_lost` those the kernel dropped; the `load` line's page faults are more (they also count faults that add no page and faults during a query), so their sum is lower even with nothing lost. `pf_host` also holds the heap's private views (GPU imports) and the zeroed pages of unmapped guest reads below 4 GiB. Every 60 s a `faults` log line lists the instructions with the most faults (module + offset, for the .map file). Diagnostics only: every page fault gets a little slower. Read once. |
| `diag` | `freeze_resample_s` | `0` | `NXRT_DIAG_FREEZE_RESAMPLE_S` | `src/diag/watchdog.cpp` | When the watchdog fires, wait this many seconds and dump every thread again if there is still no frame tick (a second sample tells a stalled thread from a busy one). 0 = one dump. The sweep sets 4. |
| `diag` | `hitch_log` | `true` | `NXRT_DIAG_HITCH_LOG` | `src/diag/gauge.cpp` | The hitch monitor: a log line for every slow frame (with its tracked causes) and a summary every `hitch_summary_s` seconds. `false`: neither. |
| `diag` | `hitch_ms` | `50` | `NXRT_DIAG_HITCH_MS` | `src/diag/gauge.cpp` | A frame longer than this many ms counts as a hitch and gets its own log line. |
| `diag` | `hitch_summary_s` | `10` | `NXRT_DIAG_HITCH_SUMMARY_S` | `src/diag/gauge.cpp` | Seconds between two hitch summary lines (frame times, hitches and their causes in the window). The F1 Debug page can change it live. |
| `diag` | `load_census` | `0` | `NXRT_DIAG_LOAD_CENSUS` | `src/gfx/nvn/nvn_replay.cpp`, `nvn_objects.cpp`, `nvn_gpu_pool.cpp`, `nvn_gpu_texture.cpp` | `nvn.census` log lines when a load starts (the frame limiter's loading detection) and 1,200 presents after it ends: the live game memory pools by kind and the bytes where two of them overlap; their host imports, copy buffers and device-local copies; the texture images by kind, by when a pool descriptor or binding last asked for them, whether they sit in a texture pool and when they were last registered there, and images the game no longer holds (orphans, storage in no pool, storage reused by a newer texture); video memory by images and buffers; and what the video memory allocator took from the driver against what it handed out (free room inside its blocks, the number and largest of the free ranges, the small-texture pools, the other heaps, and the driver memory that is not the allocator's: pool imports, sparse chunks, the upscalers). Each value with its change since the last census (the allocator line has no changes). One walk of the live textures and pools on the render thread per load (a few ms). `2`: also hashes the stored bytes of each CPU-filled texture to count duplicate copies (about a second per census). `1`: on. `0` (default): off, because the census also walks the heap with QueryWorkingSetEx, which holds the working-set lock, so write faults and write-watch arming wait behind it in play: laptop (RTX 3070 Laptop) A/B on 0.3.4, 2026-11-29, 5 runs a side, frames over 20 ms within 3 s of each census 22 [20..25] a run with it on against 1 [1..4] off, and write-watch hitch lines of 10 ms or more 6 [5..7] against 0. Turn it on for memory reports. Read once. |
| `diag` | `session_s` | `300` | `NXRT_DIAG_SESSION_S` | `src/diag/gauge.cpp` | Every this many seconds (with the hitch log on) one `session: session so far:` line for every frame presented since start: frames, seconds, mean fps, 1% and 0.1% lows (the fps of the 99th / 99.9th percentile frame time, from a 0.25 ms histogram, so hours of play still count every frame), the longest frame and the frames over 100 ms. Play mode's exit and svcExitProcess log the same as `session at exit`. Loading screens and menus count too. `0`: no periodic line (the exit line stays). |
| `diag` | `soak_csv` | empty | `NXRT_DIAG_SOAK_CSV` | `src/diag/gauge.cpp` | Path of a file that receives one JSON line every `soak_interval_s` seconds for long-session monitoring: working set, private bytes, handles, threads, frame times of the window, and every gauge the runtime registers (live Vulkan objects, NVN objects, cache sizes, kernel tables, audio and movie queues). Empty: off, nothing runs. While it is set, every submission of the game also writes two GPU timestamps: `nvn.cnt.gpu_us` is the GPU time of its submissions (overlaps counted once; per frame = delta / frames), with the `nvn.cnt.*` work counts the way to tell video memory paging from GPU work that grows. Read the file with `soak_report.py` (local test script). |
| `diag` | `soak_interval_s` | `10` | `NXRT_DIAG_SOAK_INTERVAL_S` | `src/diag/gauge.cpp` | Seconds between two lines of the soak file (0.5 or more). |
| `diag` | `wait_sites` | `false` | `NXRT_DIAG_WAIT_SITES` | `src/kernel/svc.cpp` | Diagnostic: counts the guest's waits per call site (kind, handle, caller) and logs the largest from time to time. |
| `diag` | `watchdog_boot_seconds` | `60` | `NXRT_DIAG_WATCHDOG_BOOT_SECONDS` | `src/diag/watchdog.cpp` | The freeze threshold until the first frame is presented, never below `watchdog_seconds`. Start-up (the RomFS scan, the code mods' edits, the first loads) can take longer than 10 s without anything being stuck: a Steam Deck and a GTX 970 PC each wrote a FREEZE report at 10 s with frame count 0 and then played. Read at start. |
| `diag` | `watchdog_seconds` | `10` | `NXRT_DIAG_WATCHDOG_SECONDS` | `src/diag/watchdog.cpp` | Freeze threshold in seconds. Zero or negative disables the watchdog. Read only when the start call passes no value. |
| `diag` | `ww_stats` | `false` | `NXRT_DIAG_WW_STATS` | `src/mem/write_watch.cpp` | Diagnostic: counts write-tracking faults per tracked region and logs the busiest ones. |
| `dlss` | `verbose` | `0` | `NXRT_DLSS_VERBOSE` | `src/gfx/extras/temporal_dlss.cpp` | Enable verbose Streamline logging, including informational callbacks in the runtime log. Useful for diagnosing why DLSS-G suppresses interpolation (for example window focus). Applies at the next start. |
| `fefw` | `clock_log` | `10` | `NXRT_FEFW_CLOCK_LOG` | `games/ObeliskChamber/ObeliskChamber_play.cpp` | Fortune's Weave: every this many seconds, log how fast the game's own clock ran against real time (its time manager, `1.000x` is the right speed), with the target frame rate and the last step. `0` = off. The F1 menu (Debug tab) changes it live and shows the clock's rate over the last 5 s whatever the period. |
| `fefw` | `diag_voice` | `false` | `NXRT_FEFW_DIAG_VOICE` | `games/ObeliskChamber/ObeliskChamber_frame.cpp` | Logs each combat death cry's wait, two lines a death: its start, and either the frame it asks for the voice (with whether the game plays it, or refuses it because the unit's voice is busy or voices are off) or that the wait ran out. Changes nothing; the fix itself is in `frame_fixes` (`anim`, issue #205). Read once. |
| `fefw` | `file_cache_log` | `30` | `NXRT_FEFW_FILE_CACHE_LOG` | `games/ObeliskChamber/ObeliskChamber_filecache.cpp` | Fortune's Weave: seconds between `fefw.filecache` lines with the bytes the game's file cache holds against its budget (the game evicts least-recently-used files when under 128 MiB of the budget is free, down to 512 MiB free). `0`: no lines. Read at start. |
| `fefw` | `load_prompt_files` | `false` | `NXRT_FEFW_LOAD_PROMPT_FILES` | `games/ObeliskChamber/ObeliskChamber_saveslot.cpp` | Fortune's Weave save slots, test for issue #277: while the + menu Load tab's Continue prompt shows another slot's save (at most 2 minutes), the game's other save reads go to that slot, so the character and routes it shows may be that slot's. Off until a test shows the prompt does not load those files into the playthrough in play (answer No, save, and compare the slot's files with a copy from before). Read once. |
| `fefw` | `save_log` | `false` | `NXRT_FEFW_SAVE_LOG` | `games/ObeliskChamber/ObeliskChamber_saveslot.cpp` | Fortune's Weave save slots: one `fefw.saveslot` line for every path the game asks of its save (read or write, the path, the slot in use), to see when the game reads and writes Global and its other files (issue #292). With the `fs` lines `commit <folder>: N changes` (always written) it shows whether Global was committed before a save moved to a picked slot. Changes nothing. Read once. |
| `gfx` | `device_fault` | `true` | `NXRT_GFX_DEVICE_FAULT` | `src/gfx/vk_device.cpp`, `src/gfx/vk_renderer.cpp` | Enable `VK_EXT_device_fault` where the driver offers it (descriptions only, no vendor crash dump). After a device loss the report and the log get a `Device fault info` section: the driver's description, any faulting addresses (invalid read, write or execute, with the address range) and the vendor's fault codes. An invalid read or write points at a shader or copy reaching outside its memory; none at all, with a vendor code, at a hang or timeout. Without the extension the report says so. `false`: not enabled. Read once at device creation. |
| `gfx` | `gpu_checkpoints` | `false` | `NXRT_GFX_GPU_CHECKPOINTS` | `src/gfx/vk_device.cpp`, `src/gfx/nvn/nvn_checkpoints.cpp`, `src/gfx/nvn/nvn_replay.cpp` | NVIDIA (`VK_NV_device_diagnostic_checkpoints`) or AMD (`VK_AMD_buffer_marker`: the GPU writes the marker number into a buffer when it reaches each draw or dispatch and when everything before it has finished; #157). A marker before every draw and dispatch; after a device loss the report and the log get a `GPU checkpoints` section naming the last draw or dispatch the GPU started and the last it finished (vertex, fragment and geometry shader hashes, or the compute shader hash), and the ones in flight between them. For reports of a device loss whose fault info names no shader. Costs some GPU and render-thread time: not for play. Without the extension the log says so and it stays off. Read once at device creation. `all` (#157): also a marker before every copy, clear, barrier, query reset, resolve and rendering begin, on every thread, and the report lists the last submissions with the markers each carried; for a loss before the first draw. On AMD the markers now go through the recording queue (`replay_threads = 2`) like NVIDIA's, so they stay in order with the commands. |
| `gfx` | `log_fps` | `false` | `NXRT_GFX_LOG_FPS` | `src/gfx/vk_renderer.cpp` | `1` writes one line a second with the presented frame rate and the GPU time of the present command buffer (output pass, FSR 1). |
| `gfx` | `present_log` | `true` | `NXRT_GFX_PRESENT_LOG` | `src/gfx/present_log.cpp`, `src/gfx/vk_renderer.cpp`, `src/gfx/vk_device.cpp` | Where the device has `VK_KHR_present_wait`: every present gets a present id, and a thread of its own waits for each in turn (`vkWaitForPresentKHR`, 50 ms at a time) and notes when the frame reached the screen. Every 60 s a log line (`gfx.present`): frames shown, the intervals between them in refreshes of the display (1, 2, 3 or more; under half a refresh: replaced or shown together), the share at the most common interval (evenly paced), the mean and longest interval, and the time from the present call to the screen. Off while frame generation is asked for (the wrappers own the swapchain); stops if Reflex's own present ids would go backwards. `false`: off. Read once. |
| `kernel` | `occupancy` | `0` | `NXRT_KERNEL_OCCUPANCY` | `src/kernel/occupancy.cpp` | Diagnostic, seconds between reports: how many threads of each named game pool (fefw: Basic_Worker, GFX_Worker, MOCull) are not blocked while main is blocked and while it runs (sampled every 250 us), which threads end main's waits and for how long it had waited, and kernel-lock contention. Guest threads take the game's names in the log while it is on. `0` is off. Two more lines each period split main's waits: by whether the pool thread that woke main was blocked in a kernel wait at some point during main's wait (time until its last unblock, time after) or not (it ran throughout, possibly on another job first), timed to the wake; and by length (<10 us, 10-50, 50-200, 200 us-1 ms, >1 ms), timeouts included, timed to main running again. Waits in WaitSynchronization and SleepThread are not seen. |
| `kernel` | `thread_log` | `false` | `NXRT_KERNEL_THREAD_LOG` | `src/kernel/thread_diag.cpp` | Diagnostic: every nn::os::CreateThread, SetThreadName, SetThreadCoreMask, GetThreadAvailableCoreMask and GetCurrentCoreNumber call is logged (tag `threads`) with its arguments, the guest thread it made and the caller's guest backtrace. How a game sizes its thread pools (notes/threads.md). |
| `kernel` | `wait_stats` | `0` | `NXRT_KERNEL_WAIT_STATS` | `src/kernel/kernel_sync.cpp` | Seconds between log lines of per-thread kernel wait statistics (blocks per wait kind, time blocked, wake latency histogram, the thread's priority and core). `0` is off. |
| `latency` | `log_timings` | `0` | `NXRT_LATENCY_LOG_TIMINGS` | `src/gfx/extras/extras_state.cpp` | `1` writes one line of Reflex timings to the log every second. Same reading rules as `latency` `mode`. Applies at the next start. |
| `log` | `async` | `true` | `NXRT_LOG_ASYNC` | `src/diag/log.cpp` | Info, debug and trace lines and warnings are written and flushed by a writer thread, so the thread that logs (the render thread's hitch and census lines, the replay's stats) does not wait for the file. Errors, `log_flush` and `log_shutdown` write everything queued and then their own line on the calling thread, in order, so a crash report is complete on disk. `false`: every line is written on the logging thread, flushed on warnings and every 100 lines (as before). Read at log start. |
| `log` | `repeat_limit` | `30` | `NXRT_LOG_REPEAT_LIMIT` | `src/diag/log.cpp` | At most this many info / debug / trace lines from one call site (one format string) in 10 s; the rest are left out and counted, and the site's next line after the window is preceded by `log: N more lines from <tag>'s "<format>" in 10 s were left out`. Errors, warnings and the start-up settings dump (`config` lines) are never held back. `0`: no limit (the test process runs with 0). Read at log start. |
| `media` | `movie_log` | `false` | `NXRT_MEDIA_MOVIE_LOG` | `src/media/movie_mf.cpp` | One log line per sample read and per input buffer sent to a decoder. Very verbose. |
| `media` | `movie_trace` | `true` | `NXRT_MEDIA_MOVIE_TRACE` | `src/media/video_codec.cpp` | Logs the first calls of the game's movie and codec imports (once each). |
| `media` | `video_decoder_log` | `false` | `NXRT_MEDIA_VIDEO_DECODER_LOG` | `src/media/movie_vdec.cpp`, `video_codec.cpp` | Verbose log of the host video decoders. |
| `nvn` | `log_first_calls` | `3` | `NXRT_NVN_LOG_FIRST_CALLS` | `src/gfx/nvn/nvn_loader.cpp` | Calls of each unimplemented NVN entry point logged at Info; later calls are counted and logged at Trace. |
| `nvn` | `tex_prep_log` | `false` | `NXRT_NVN_TEX_PREP_LOG` | `src/gfx/nvn/nvn_gpu_texture.cpp` | One log line per texture upload: format, size, and whether the data came from a background job or was prepared on the render thread, with the time spent. |
| `play` | `log_status` | `false` | `NXRT_PLAY_LOG_STATUS` | `src/gfx/play/play.cpp` | One status line per second in the log. |
| `sched` | `place_log` | `false` | `NXRT_SCHED_PLACE_LOG` | `src/kernel/host_place.cpp` | Diagnostic: about 30 s in, one line with every registered thread's ideal processor and priority. |
| `svc` | `unknown_log_limit` | `100` | `NXRT_SVC_UNKNOWN_LOG_LIMIT` | `src/kernel/svc.cpp` | Each unknown SVC number is logged for its first N calls, then every 1000th call. Read on the first unknown SVC. |

## Profiling and GPU timing

Sampling profiler, frame trace, GPU busy time and pass timestamps.

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `fefw` | `step_csv` | empty | `NXRT_FEFW_STEP_CSV` | `games/ObeliskChamber/ObeliskChamber_play.cpp` | Debug: path of a CSV that gets one line per frame with the game's time step and `smooth_step`'s correction. |
| `nvn` | `census_blocks` | `1` | `NXRT_NVN_CENSUS_BLOCKS` | `src/gfx/nvn/nvn_replay.cpp`, `src/gfx/vk_device.cpp` | At each load census, a line on what the video heap's blocks hold, by kind: textures, render targets, storage images, buffers. It also counts how many blocks hold textures only (moving textures could empty them), how many hold other allocations as well, and how many are under half used. For the defragmentation plan (#155). Walks every live image and buffer once per load: a few ms. `0`: off. |
| `nvn` | `census_sec` | `0` | `NXRT_NVN_CENSUS_SEC` | `src/gfx/nvn/nvn_replay.cpp` | Every this many seconds, an `nvn.census` log block for one frame: per render target (size, colour count and format, depth format) and fragment shader the draws and passes, largest targets first; per compute shader the dispatches and work groups; the texture copies. `0`: off. |
| `nvn` | `frame_csv` | empty | `NXRT_NVN_FRAME_CSV` | `src/gfx/nvn/nvn_present.cpp` | Frame pacing record: one line per present (number, the time it left the frame limiter, the time its present call returned, the limiter's wait, the game's rate, the time inside the renderer's present call, the Reflex sleep of DLSS-G). Time 0 is the log line `frame csv ...: its time 0`. Window runs only (a headless run has no limiter). |
| `nvn` | `pass_labels` | `0` | `NXRT_NVN_PASS_LABELS` | `src/gfx/nvn/nvn_replay.cpp` | A profiling aid for GPU capture tools (Nsight GPU Trace, RenderDoc). `1`: every render pass and every compute dispatch gets a Vulkan debug label of its own, under the game's own debug groups, so a capture splits each command list by pass. A pass is named `pNNN WxH cN:format dFormat` (NNN counts the passes of the frame, so a pass keeps its name from frame to frame; formats are Vulkan format numbers); a dispatch is `cs` and the first 8 digits of its shader's hash. `2`: also, inside a pass, one label `fs` + hash per run of draws with the same fragment shader, so a capture gives the GPU time per shader. When the game pushes or pops a group in the middle of a pass, the pass's labels are closed and opened again around it. Needs `VK_EXT_debug_utils`. `0`: no labels beyond the game's. Read once. |
| `nvn` | `replay_stats` | `0` | `NXRT_NVN_REPLAY_STATS` | `src/gfx/nvn/nvn_replay.cpp`, `tools/perf/perf_report.py` | Measurement only. `N`: every N presents, `nvn.rstats` lines give the render thread's replay time per frame and per draw by phase (draw setup, the draw call, compute results, dispatches), with the counts behind them. The timing reads the CPU's time stamp counter about 40 times a draw, and that costs time too: a second line, `stats' own cost`, gives the reads per frame, one read's cost measured on this CPU, their total in ms per frame and the replay total without them. It is a lower bound (a read also holds up the work around it), so compare a run with the stats off (the session line) before setting these totals against a frame budget. `perf_report.py` shows the own cost as a row. `0`: off, no reads. Read once. |
| `prof` | `gpu_passes` | `false` | `NXRT_PROF_GPU_PASSES` | `src/gfx/nvn/nvn_gpu.cpp`, `src/gfx/nvn/nvn_replay.cpp` | With the frame trace or `gpu_stats` on: GPU timestamps between the render passes of every submission. The trace gets one event `gp:<label>` per interval (`gap`: copies, dispatches and barriers between passes, `pass WxH cN:fmt dfmt`: one render pass, with the draw count as argument, `tail`) so the GPU time can be added up per pass kind. Costs a pipeline drain per timestamp: for profiling only. `scene_report.py --gpu` prints the table. |
| `prof` | `gpu_stats` | `0` | `NXRT_PROF_GPU_STATS` | `src/gfx/nvn/nvn_gpu.cpp` | N > 0: every N presented frames one log line (`nvn.gpustats`) with the GPU time per frame (avg, p50, p90, p99, max: the sum of each submission's first-to-last GPU timestamp, the present's own command buffer not included) and per frame the draws, passes, pass breaks, dispatches, clears, copies, submissions, full barriers (and how many of them the game asked for), image barriers, texture uploads and dispatch barriers left out (`dispatch_barriers`). Two more lines name where the full barriers and the ended render passes come from: `full barriers by caller` and `pass ends by caller`, per frame by the calling function and line in the runtime's source, the 12 most frequent (a pass ended inside a helper such as `cs_close` or `wm_close` counts under the helper). With `gpu_passes = true` as well (no frame trace needed) it adds the 40 most expensive pass-profiler labels in ms per frame; those timestamps drain the GPU, so take the totals from a run without `gpu_passes`. Costs two timestamps per submission. Read once. |
| `prof` | `hitch_ms` | `0` | `NXRT_PROF_HITCH_MS` | `src/diag/sampler.cpp` | Slow frames only: the sampling profiler keeps the samples taken while the frame in progress is already this many ms old and labels them `f<frame>`, the frame number of the log's hitch line, so each slow frame has its own stacks. Nothing is sampled while frames come in time. `sample_hz` defaults to 500 with it, modules without a linker map are written with exact offsets (`sample_exact`) and lifted game code as `f_<guest address>`. `tools/perf/prof_hitch.py prof_samples.folded --log fefw.log --map fefw_rt.map` prints the top functions per slow frame and thread. `0` is off. |
| `prof` | `sample_exact` | `false` (`true` with `hitch_ms`) | `NXRT_PROF_SAMPLE_EXACT` | `src/diag/sampler.cpp` | Samples in modules without symbols keep their exact offset (to resolve with that module's map) instead of a 4 KiB bucket. |
| `prof` | `sample_hz` | `0` | `NXRT_PROF_SAMPLE_HZ` | `src/diag/sampler.cpp` | Sampling profiler for machines without a profiler that can run unelevated: that many times a second every registered thread is stopped briefly and its host stack read; each sample is weighted by the CPU cycles the thread used since its last sample. `0` is off (maximum 2000). The result is written at shutdown to `sample_out`. |
| `prof` | `sample_offsets` | empty | `NXRT_PROF_SAMPLE_OFFSETS` | `src/diag/sampler.cpp` | Comma-separated symbols whose frames the sampling profiler names `symbol+0x<offset>` (instruction-level hot spots of a few functions). An entry is the symbol as the linker map writes it, or a plain function name: `resolve_read` matches every `...::resolve_read(...)`. |
| `prof` | `sample_out` | `prof_samples.folded` | `NXRT_PROF_SAMPLE_OUT` | `src/diag/sampler.cpp` | Folded stacks of the sampling profiler (`label;thread;outermost;...;leaf kilocycles`, one per sample; the label is the scene a test script marked with `@log SCENE start NAME`). `prof_report.py` turns it into tables. |
| `prof` | `sample_threads` | empty | `NXRT_PROF_SAMPLE_THREADS` | `src/diag/sampler.cpp` | Comma list of thread names (e.g. `main,nvn-render`) the sampling profiler samples. Empty: all. |
| `prof` | `stall_ms` | `0` | `NXRT_PROF_STALL_MS` | `src/diag/ftrace.cpp` | With a trace on: when no frame was presented for this many milliseconds, dump every thread's stack to `<trace>.stacks` (up to four times per stall) and, when the stall ends, the CPU time each thread used in it. Analyse with `scripts/prof/stack_report.py`. |
| `prof` | `trace` | empty | `NXRT_PROF_TRACE` | `src/diag/ftrace.cpp` | Frame trace file: zones of the render path, slow SVCs and slow HLE calls with their threads and times, flushed once a second. Analyse with `scripts/prof/ftrace_report.py`. Empty: off (one relaxed load per zone). |
| `prof` | `trace_events` | `6000000` | `NXRT_PROF_TRACE_EVENTS` | `src/diag/ftrace.cpp` | Size of the event array (24 bytes each, allocated when the trace starts); events past it are dropped. |
| `prof` | `trace_flush_locked` | `false` | `NXRT_PROF_TRACE_FLUSH_LOCKED` | `src/diag/ftrace.cpp` | Measurement: the frame trace's writer flushes under the names lock, as before (to compare). |

## Measurement switches

Keys that exist to compare two paths in one run, or to change shaders for a measurement. Off by default; never for players.

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `latency` | `ab_toggle_s` | `0` | `NXRT_LATENCY_AB_TOGGLE_S` | `src/gfx/extras/lowlat.cpp` | Test aid, not a user setting: flips the low-latency mode on and off every N seconds and resets the timing averages, for A/B comparisons. `0`: off. |
| `nvn` | `gpl_ab` | `0` | `NXRT_NVN_GPL_AB` | `src/gfx/nvn/nvn_pipeline.cpp`, `src/gfx/nvn/nvn_gpl.cpp` | Measurement only. N > 0 keeps the linked and the replacement pipeline of every draw and uses one or the other in alternating windows of N presents (log lines "ab: present ..."), so one run compares the two. Report: `gplopt_ab_report.py`. |
| `nvn` | `gpl_ab_pause` | `0` | `NXRT_NVN_GPL_AB_PAUSE` | `src/gfx/nvn/nvn_gpl.cpp` | Measurement only. N > 0: the compile threads rest in every other window of N presents. Slows loading (draws wait for parts); not for play. |
| `nvn` | `gpl_lto` | `false` | `NXRT_NVN_GPL_LTO` | `src/gfx/nvn/nvn_gpl.cpp` | Ask the driver to optimise the linked pipeline (costs more at the draw, keeps the optimisation data of every part in memory). For comparisons. |
| `nvn` | `gpuperf_ab` | `0` | `NXRT_NVN_GPUPERF_AB` | `src/gfx/nvn/nvn_replay.cpp` | Measurement only. N > 0: `pool_mirror` and `pass_barriers` are off in even windows of N presents and as set in odd ones, so one run compares both (trace marks `gpuperf.on` / `gpuperf.off`). Read once. |
| `nvn` | `lean_ab` | `0` | `NXRT_NVN_LEAN_AB` | `src/gfx/nvn/nvn_replay.cpp` | Measurement only. `1` with `replay_stats = N`: `lean_draws` is on and off in alternating stats windows of N presents, so one run compares both on the same scene. The part of `lean_draws` in `nvn_gpu_texture.cpp` (the format check) follows the setting, not the windows. |
| `nvn` | `no_unroll` | empty | `NXRT_NVN_NO_UNROLL` | `src/gfx/nvn/nvn_pipeline.cpp`, `src/gfx/nvn/nvn_spirv_patch.cpp` | A measurement switch. Shader hash prefixes separated by commas or spaces, or `all`: when such a shader's module is made, each of its loops gets the SPIR-V loop control `DontUnroll`, a hint to the driver's compiler not to unroll it. Results do not change; the compiled shader may be smaller and hold fewer registers, or the driver may ignore the hint. A changed module is a new shader to the driver: its pipelines compile once more. Empty: nothing changes. Read once. |
| `nvn` | `out_prog_ab` | `0` | `NXRT_NVN_OUT_PROG_AB` | `src/gfx/nvn/nvn_replay.cpp` | Measurement only. `1` with `replay_stats = N`: `out_prog_dirty` and `out_memo_held` are on and off together in alternating stats windows of N presents; a second `nvn.rstats` line per window gives `out_prog_dirty 0/1` and the short and full passes a frame by cause. |
| `nvn` | `relax_exact` | empty | `NXRT_NVN_RELAX_EXACT` | `src/gfx/nvn/nvn_pipeline.cpp`, `src/gfx/nvn/nvn_spirv_patch.cpp` | A measurement switch. Shader hash prefixes separated by commas or spaces, or `all`: when such a shader's module is made, its `NoContraction` decorations (the translator marks nearly every float result "exact as written") are dropped, so the driver's compiler may fuse, reorder and simplify its float maths. Results can differ in the last bits, so compare screenshots. A changed module is a new shader to the driver: its pipelines compile once more. Empty: nothing changes. Read once. |
| `nvn` | `spirv_salt` | empty | `NXRT_NVN_SPIRV_SALT` | `src/gfx/nvn/nvn_pipeline.cpp`, `src/gfx/nvn/nvn_gpl.cpp` | Measurement only. Adds this text to every shader module as a source-extension string so the driver sees new shaders and compiles them from scratch, as on a player's first run, without touching the driver's cache on disk. Use a new text for every cold run. |

## Frame traces, dumps and picture debugging

Trace one frame, snapshot targets, dump textures or shaders, isolate a draw.

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `boot` | `screenshot_at` | `0` | `NXRT_BOOT_SCREENSHOT_AT` | `game-build/src/mpr_main.cpp` | Seconds after start to write `shot_<n>.png` of the presented frame, in the working directory. `0`: off. |
| `boot` | `screenshot_every` | `0` | `NXRT_BOOT_SCREENSHOT_EVERY` | `game-build/src/mpr_main.cpp` | Repeats `screenshot_at` every N seconds. `0`: once only. |
| `diag` | `trace_limit` | `50` | `NXRT_DIAG_TRACE_LIMIT` | `src/diag/trace_sites.cpp` | With `trace_sites`: the number of hits logged per site. |
| `diag` | `trace_peek` | empty | `NXRT_DIAG_TRACE_PEEK` | `src/diag/trace_sites.cpp` | With `trace_sites`: registers and memory to print at each hit (a comma list, see `trace_sites.cpp`). |
| `diag` | `trace_sites` | empty | `NXRT_DIAG_TRACE_SITES` | `src/diag/trace_sites.cpp` | Debug: a comma list of guest addresses; each hit of one is logged (up to `trace_limit` times). |
| `dlss` | `dump_every` | `0` | `NXRT_DLSS_DUMP_EVERY` | `src/gfx/nvn/api_dlss_replay.cpp` | Debugging: evaluation N, 2N, ... of a network and the one after each write `dlss_<network>_<evaluation>_in.png` / `_out.png` (input and result, exposed so the input's mean luma shows as 0.18), `_in.bin` (raw rgba16f input), `_mv.bin` (raw rg16f motion vectors) and `_frame.txt` (sizes, jitter, motion vector scale) into the working directory; four pairs at most. `0`: off. |
| `dlss` | `frame_gen_dump_at` | empty | `NXRT_DLSS_FRAME_GEN_DUMP_AT` | `src/gfx/extras/framegen_ffx.cpp` | Debugging, `frame_gen = fsr3`: a comma list of seconds after start at which a real frame, the generated one and their inputs are written to files. |
| `dlss` | `frame_gen_dump_every` | `0` | `NXRT_DLSS_FRAME_GEN_DUMP_EVERY` | `src/gfx/extras/framegen_ffx.cpp` | Debugging, `frame_gen = fsr3`: every N presented frames (4 at most) writes a real frame, the generated one after it and the next real one as `fg_<frame>_<i>_<real|generated>.png` in the working directory (the composition then goes through a callback of ours). `frame_gen_dump_at` (a comma list of seconds after the swapchain was made) dumps at those times instead. |
| `dlss` | `jitter_sign` | `0` | `NXRT_DLSS_JITTER_SIGN` | `src/gfx/nvn/api_dlss_replay.cpp` | Debugging: flips the game's jitter (bit 0 x, bit 1 y) before any upscaler sees it. |
| `dlss` | `mv_sign` | `0` | `NXRT_DLSS_MV_SIGN` | `src/gfx/nvn/api_dlss_replay.cpp` | Debugging: flips the game's motion vectors (bit 0 x, bit 1 y). |
| `dlss` | `xess_jitter_scale` | `1` | `NXRT_DLSS_XESS_JITTER_SCALE` | `src/gfx/extras/temporal_xess.cpp` | Debugging: a factor for both jitter components XeSS is given (`xessSetJitterScale`; `-1` flips them). Read when the XeSS context is made. |
| `dlss` | `xess_mv_sign` | `0` | `NXRT_DLSS_XESS_MV_SIGN` | `src/gfx/extras/temporal_xess.cpp` | Debugging: bit 0 flips the x and bit 1 the y component of the motion vectors XeSS is given. Read when the XeSS context is made. |
| `fefw` | `config_set` | (empty) | `NXRT_FEFW_CONFIG_SET` | `games/ObeliskChamber/ObeliskChamber_res.cpp` | Fortune's Weave, an experiment key: a list `offset=f<float>`, `offset=b<byte>` or `offset=i<int>` (e.g. `0x3c=f0.5, 0x38=b0`) written into every render config's quality fields (offsets 0x10 to 0x7f) at start, after `quality = docked`. The game's own values per config are logged once as `render config N quality fields`. |
| `fefw` | `prompt_dump` | empty | `NXRT_FEFW_PROMPT_DUMP` | `games/ObeliskChamber/ObeliskChamber_prompts.cpp` | Fortune's Weave, debug: a folder where every glyph cell drawn (and the game's originals) is written as a `.pgm`. |
| `fefw` | `tw_hooks` | `0` | `NXRT_FEFW_TW_HOOKS` | `games/ObeliskChamber/ObeliskChamber_twprobe.cpp` | Debug (text-box probe): `2` logs the calls of the game's text print function. |
| `fefw` | `tw_probe` | `0` | `NXRT_FEFW_TW_PROBE` | `games/ObeliskChamber/ObeliskChamber_twprobe.cpp` | Fortune's Weave, debug: at this many seconds after play mode starts, find the objects whose vtables `[fefw] tw_probe_vt` lists (hex module offsets, default nn::ui2d::TextBox and ui::control::TextBoxEx) in the guest heap, sample them and what they point to every 2 ms for `[fefw] tw_probe_ms` (default 4000), and log the words that change step by step. `[fefw] tw_probe_watch` = 1 or 2 (2 needs `[nvn] draw_bt`) and `[fefw] tw_probe_off` instead write-protect one field of the dialogue's TextBox and log every write (host function, guest function, x30). Used to hunt the dialogue typewriter (notes/fps120.md). `0` = off. |
| `fefw` | `tw_probe_ms` | `4000` | `NXRT_FEFW_TW_PROBE_MS` | `games/ObeliskChamber/ObeliskChamber_twprobe.cpp` | Debug, with `tw_probe`: how long, in ms, the found text boxes are watched. |
| `fefw` | `tw_probe_off` | `0x112` | `NXRT_FEFW_TW_PROBE_OFF` | `games/ObeliskChamber/ObeliskChamber_twprobe.cpp` | Debug, with `tw_probe`: offset inside a text box of the field watched (the text length). |
| `fefw` | `tw_probe_vt` | `0x1fc9990,0x213d4f8` | `NXRT_FEFW_TW_PROBE_VT` | `games/ObeliskChamber/ObeliskChamber_twprobe.cpp` | Debug, with `tw_probe`: the vtables (main offsets) of the objects looked for. |
| `fefw` | `tw_probe_watch` | `0` | `NXRT_FEFW_TW_PROBE_WATCH` | `games/ObeliskChamber/ObeliskChamber_twprobe.cpp` | Debug, with `tw_probe`: `1` also watches the found text boxes for changes. |
| `fefw` | `ultrawide_map_diag` | `0` | `NXRT_FEFW_ULTRAWIDE_MAP_DIAG` | `games/ObeliskChamber/ObeliskChamber_wide.cpp` | Debug (#66): on an output wider than 16:9, at the end of the world / quest map's dots batch, logs (at most every 2 s, 12 times) the 2D primitive buffer's vertices that no map batch squeezed this frame, as runs of indices with their x and y range and colour word, and the batches that were squeezed. Finds the drawer of the thick dark route curves. `1` on. Read at start. |
| `fefw` | `ultrawide_skip` | empty | `NXRT_FEFW_ULTRAWIDE_SKIP` | `games/ObeliskChamber/ObeliskChamber_wide.cpp` | Debug: ultrawide hook groups to leave out, comma separated: `camera`, `ui`, `backdrop`, `scissor`, `markers`, `fx`, `fxclip`, `movie`, `statgraph`, `maproutes`. |
| `gfx` | `screenshot` | empty | `NXRT_GFX_SCREENSHOT` | `src/gfx/scene_runner.cpp` | PNG path: the frame loop writes the presented image of `screenshot_frame` there. |
| `gfx` | `screenshot_frame` | `60` | `NXRT_GFX_SCREENSHOT_FRAME` | `src/gfx/scene_runner.cpp` | Frame number captured when `screenshot` is set. |
| `gfx` | `screenshot_thumb` | `false` | `NXRT_GFX_SCREENSHOT_THUMB` | `src/gfx/vk_renderer.cpp` | Next to every screenshot, `<file>.png.thumb`: the picture averaged down to 320 pixels wide as raw RGB, for `tools/perf/shot_diff.py` (which needs no PNG decoder). `tools/perf/ab_run.ps1` turns it on. Read once. |
| `hle` | `trace` | empty | `NXRT_HLE_TRACE` | `src/core/dispatch.cpp` | Name prefix of the imports to log. Every call of an import whose name starts with it is logged in order (`hle-trace #n name(x0..x3) lr -> result`). Empty: off. Use it to see the order in which the game calls an API during start-up. |
| `hle` | `trace_limit` | `20000` | `NXRT_HLE_TRACE_LIMIT` | `src/core/dispatch.cpp` | Number of traced calls logged before `hle` `trace` stops logging. |
| `menu` | `debug_nav` | `false` | `NXRT_MENU_DEBUG_NAV` | `games/ObeliskChamber/ObeliskChamber_menu.cpp` | Test aid: logs the F1 menu's gamepad cursor (focused item, popup) whenever it changes (notes/menu.md). |
| `nvn` | `debug_null_format` | empty | `NXRT_NVN_DEBUG_NULL_FORMAT` | `src/gfx/nvn/nvn_replay.cpp` | Debug: every sampled texture of this NVN format (and size, e.g. `RGBA8:256x64`) gets the dummy texture, to isolate a picture fault. |
| `nvn` | `draw_bt` | `false` | `NXRT_NVN_DRAW_BT` | `src/gfx/nvn/api_cmd_work.cpp` | Debug: a 6-vertex instanced draw whose instance count changed logs the guest's frame-pointer backtrace (`nvn.drawbt`, 60 lines at most) and publishes the ui2d TextBox being drawn for `[fefw] tw_probe_watch = 2` (notes/fps120.md). |
| `nvn` | `draw_log_vs` | empty | `NXRT_NVN_DRAW_LOG_VS` | `src/gfx/nvn/nvn_replay.cpp` | Debug: comma list of vertex-shader hash prefixes. Every replayed draw with one of them is logged at Info under `nvn.drawlog`: presented frame, vertex count, instance count and the vertex stage's first four uniform blocks. Empty: off. |
| `nvn` | `dump_astc` | empty | `NXRT_NVN_DUMP_ASTC` | `src/gfx/nvn/nvn_texdata.cpp` | Debug: a folder that receives level 0 of every ASTC texture (of width `dump_astc_w`) as raw blocks, to decode with another decoder. |
| `nvn` | `dump_astc_w` | `0` | `NXRT_NVN_DUMP_ASTC_W` | `src/gfx/nvn/nvn_texdata.cpp` | With `dump_astc`: only textures this wide. `0`: any. |
| `nvn` | `dump_missing` | empty | `NXRT_NVN_DUMP_MISSING` | `src/gfx/nvn/nvn_shaders.cpp` | Folder that receives every shader block the shader cache has no translation for, as `code_<hash>.bin`, `ctrl_<hash>.bin` and `manifest.tsv`, for `spirv_harness --batch`. Empty: off. |
| `nvn` | `rt_check` | `false` | `NXRT_NVN_RT_CHECK` | `src/gfx/nvn/nvn_replay.cpp`, `nvn_objects.cpp`, `nvn_gpu_texture.cpp` | Debug: every answer of the render thread's memo caches (`resolve_memo`, `out_memo`, `pool_cache`, the held-result short path) is checked against a full lookup; mismatches are counted in the `replay_stats` line and logged. Costs 15 to 25 fps. |
| `nvn` | `shader_replace_dir` | empty | `NXRT_NVN_SHADER_REPLACE_DIR` | `src/gfx/nvn/nvn_pipeline.cpp` | A measurement switch. A folder of replacement SPIR-V modules. When a shader module is made and the folder holds `<hash>_<words>.spv` (the shader's 16-digit hash, an underscore, and the word count of the module being made), that file is used in its place, and the usual changes then apply to it. The word count keeps a replacement for the translated shader away from the variants made from it. Each use is logged. When the folder has a file for the hash under another word count, the module being made is written there as `<hash>_<words>.orig.spv`, to build the replacement from. It tests whether the same shader built another way (optimised, or decompiled and compiled again) runs faster. A replacement is derived from the game's shader, so it stays on the tester's disk: nothing ships one. Empty: nothing changes. Read once. |
| `nvn` | `shot_dir` | `shots` | `NXRT_NVN_SHOT_DIR` | `src/gfx/nvn/nvn_present.cpp` | Folder that `shot_frames` writes to, relative to the working directory. |
| `nvn` | `shot_frames` | empty | `NXRT_NVN_SHOT_FRAMES` | `src/gfx/nvn/nvn_present.cpp` | Presented frames to save as PNG, counted from 1: a comma list of numbers and `from:to:step` ranges (e.g. `300,1000:2000:50`). Files are `<shot_dir>/<number, 6 digits>.png`. Lets a run be compared frame by frame with a reference capture. |
| `nvn` | `skip_fs_file` | empty | `NXRT_NVN_SKIP_FS_FILE` | `src/gfx/nvn/nvn_replay.cpp` | A text file of shader hash prefixes (whitespace-separated): draws with such a fragment shader and dispatches with such a compute shader are not recorded. `#198` or `#198-210` skip draws by number. Read again every half second, so saving the file while the game runs switches the skips; each change is logged. For measuring what a shader costs: the picture is wrong while it is skipped. |
| `nvn` | `trace_after_fs` | empty | `NXRT_NVN_TRACE_AFTER_FS` | `src/gfx/nvn/nvn_replay.cpp` | Hash prefix of a fragment shader. The frame after the first one that draws with that shader is traced, so the trace follows the scene rather than a frame number (which differs between runs). Only fires after `trace_min_sec`. |
| `nvn` | `trace_dump_tex` | empty | `NXRT_NVN_TRACE_DUMP_TEX` | `src/gfx/nvn/nvn_replay.cpp` | Folder for the textures a traced frame samples: the texture data as prepared for the GPU, and the raw level 0 as the GPU holds it (`gpu_t<id>.bin`), to compare the two. Empty: off. |
| `nvn` | `trace_frame` | empty | `NXRT_NVN_TRACE_FRAME` | `src/gfx/nvn/nvn_replay.cpp` | Presented frame number, or a comma list (`6050` or `6050,9300`). Every draw, clear, copy and dispatch of a traced frame is logged at Info under `nvn.trace`: programs, render targets, sampled textures, blend and depth state. |
| `nvn` | `trace_min_sec` | `0` | `NXRT_NVN_TRACE_MIN_SEC` | `src/gfx/nvn/nvn_replay.cpp` | Seconds after the first draw before `trace_after_fs` can fire. |
| `nvn` | `trace_sec` | `0` | `NXRT_NVN_TRACE_SEC` | `src/gfx/nvn/nvn_replay.cpp` | Traces the first frame presented this many seconds after the game submits its first frame. `0`: off. |
| `nvn` | `trace_snap` | empty | `NXRT_NVN_TRACE_SNAP` | `src/gfx/nvn/nvn_replay.cpp` | Draw numbers of the traced frame, a comma list (`253,300`). After each of those draws the colour and depth targets are copied to `snap_d<draw>_t<id>_<format>.png`. |
| `nvn` | `trace_snap_cs` | empty | `NXRT_NVN_TRACE_SNAP_CS` | `src/gfx/nvn/nvn_replay.cpp` | Comma list of compute-shader hash prefixes. After every dispatch of the traced frame with one of them, the textures and images it binds are copied to `snap_c<dispatch>_<hash>_t<id>_<format>.png` (float formats also as `.png.bin`, the texel bytes). |
| `nvn` | `trace_snap_fs` | empty | `NXRT_NVN_TRACE_SNAP_FS` | `src/gfx/nvn/nvn_replay.cpp` | Comma list of fragment-shader hash prefixes. Every draw of the traced frame whose fragment shader hash starts with one of them is snapped, as `trace_snap` does. |
| `nvn` | `trace_snap_sampled` | `0` | `NXRT_NVN_TRACE_SNAP_SAMPLED` | `src/gfx/nvn/nvn_replay.cpp` | `1`: a snapshot draw also copies the textures that draw samples. |
| `nvn` | `trace_tex_events` | `0` | `NXRT_NVN_TRACE_TEX_EVENTS` | `src/gfx/nvn/nvn_texture_registry.cpp` | `1`: logs the life of the 128 x 128 textures with six layers and eight levels at Info under `nvn.tev`: creation, CPU writes, uploads and copies. |
| `nvn` | `trace_ubo_bytes` | `768` | `NXRT_NVN_TRACE_UBO_BYTES` | `src/gfx/nvn/nvn_replay.cpp` | With a frame trace: how many leading bytes of each uniform block are printed (16 to 65536). |
| `nvn` | `ubo_watch` | empty | `NXRT_NVN_UBO_WATCH` | `src/gfx/nvn/nvn_replay.cpp` | A measurement switch. A fragment shader hash prefix: for every draw with that shader, the bytes of each uniform block bound to the fragment stage (banks c3 to c18) are compared with the previous draw's. Every 300 such draws an `nvn.ubowatch` log line per block says how many 32-bit words ever changed, and two files per block are written to the working directory: `ubo_watch_<hash>_c<bank>.bin` (the first draw's bytes) and `.var` (one byte per word: the number of draws that changed it, at most 255). It shows how much of a shader's input stays constant during play. Empty: off. Read once. |
| `play` | `pointer_draw` | `false` | `NXRT_PLAY_POINTER_DRAW` | `src/gfx/play/play.cpp` | Test aid: draws an arrow at the menu pointer into the game's own frame, so a game screenshot shows where the pointer is (the OS cursor is not part of the frame). |
| `upscale` | `jitter_sign` | `0` | `NXRT_UPSCALE_JITTER_SIGN` | `src/gfx/extras/temporal.cpp` | Debugging: flips the sign of the jitter handed to FSR 3 / DLSS (bit 0 x, bit 1 y). Read at the first temporal frame. |

## Test aids and fault injection

Make a run fail, slow down or behave like other hardware on purpose, and drive the game without a player.

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `audio` | `paced_ppm` | `0` | `NXRT_AUDIO_PACED_PPM` | `src/services/audio_paced.cpp` | Clock error of the paced sink in parts per million (positive: the simulated device runs fast). Used to check that the renderer follows a device clock that is not exactly the host's. |
| `boot` | `headless_height` | `720` | `NXRT_BOOT_HEADLESS_HEIGHT` | `game-build/fefw/src/fefw_main.cpp` | Height of the offscreen picture with `[boot] gfx = headless` (tests). |
| `boot` | `headless_width` | `1280` | `NXRT_BOOT_HEADLESS_WIDTH` | `game-build/fefw/src/fefw_main.cpp` | Width of the offscreen picture with `[boot] gfx = headless` (tests). |
| `boot` | `max_seconds` | `0` | `NXRT_BOOT_MAX_SECONDS` | `game-build/src/mpr_main.cpp` | After this many seconds the process logs a state summary and ends with exit code 124, even if the game is still running. `0`: no limit. `--max-seconds` sets it. |
| `boot` | `press` | empty | `NXRT_BOOT_PRESS` | `game-build/src/mpr_main.cpp` | Scripted button presses for player 1, a comma list such as `A@12,A@20:500,PLUS@30,A#1500`. `NAME@seconds` counts from start, `NAME#frame` counts presented frames of the NVN back end, and `:ms` sets the hold (default 300). Names: A, B, X, Y, PLUS, MINUS, UP, DOWN, LEFT, RIGHT, L, R, ZL, ZR. |
| `diag` | `fail_small_pool_import` | `false` | `NXRT_DIAG_FAIL_SMALL_POOL_IMPORT` | `src/gfx/nvn/nvn_gpu_pool.cpp` | Test aid: one small memory pool import fails on purpose, to check the error path. |
| `diag` | `fail_small_vk_allocation` | `false` | `NXRT_DIAG_FAIL_SMALL_VK_ALLOCATION` | `src/gfx/vk_device.cpp` | Test aid: one small Vulkan memory allocation fails on purpose, to check the error path. |
| `dlss` | `frame_gen_test_refresh_hz` | `0` | `NXRT_DLSS_FRAME_GEN_TEST_REFRESH_HZ` | `src/gfx/nvn/nvn_present.cpp` | Test aid, not a user setting: the display refresh rate the vsync rule of frame generation assumes (`frame_gen_pacing`); the display itself is unchanged. `0`: the real one. |
| `dlss` | `test_fail_after_s` | `0` | `NXRT_DLSS_TEST_FAIL_AFTER_S` | `src/gfx/extras/temporal_dlss.cpp` | Test aid: one DLSS evaluation this many seconds after the first is treated as failed (error 39), to watch the retry on a GPU with video memory to spare. `0`: off. |
| `fefw` | `fps240` | `0` | `NXRT_FEFW_FPS240` | `games/ObeliskChamber/ObeliskChamber_play.cpp` | Fortune's Weave, **for testing**: `1` runs gameplay at a 240 fps target (wins over `fps120` and `fps60`), so at low resolutions the frame rate rises until the CPU or GPU stops it instead of the game's 120. The same path as `fps120`: the display rate and the target become 240, menus keep 60 (interval 4), the runtime's present rate follows, and a numeric `[display] fps_limit` below 240 is raised to 240 (a frame limit of Refresh rate or vsync still holds it to the display's). 240 is the highest rate the frame-rate fixes follow (their scale stops at 1/8 of a 30 fps step); `smooth_step` keeps the clock right below 240. Not checked at odd rates for players: cloth, physics substeps and frame-counted effects may look off. An ini tweak only: no menu offers it (the F1 menu's rate shows "Custom" while it is on), and a rate chosen in the F1 menu, the Recomp Options screen or the launcher turns it off. Read at start. |
| `gfx` | `defrag_test_moves` | `0` | `NXRT_GFX_DEFRAG_TEST_MOVES` | `src/gfx/nvn/nvn_gpu_texture.cpp` | Test aid for the defragmentation plan: every present, this many textures are made again in new memory with their content copied on the GPU (`tex_move`), taken in turn from the ones that can move (sampled only, whole, alone on their storage, 2D, nothing pending). A run with screenshots against `0` shows whether a move is ever visible. Logs `defrag test: N textures moved` every 10 s. `0`: off. Not for play: it costs GPU copies every frame. |
| `gfx` | `headless` | `false` | `NXRT_GFX_HEADLESS` | `src/gfx/vk_device.cpp`, `src/gfx/scene_runner.cpp` | No window and no surface: rendering goes to offscreen images (screenshots and automated tests). |
| `gfx` | `hidden` | `false` | `NXRT_GFX_HIDDEN` | `src/gfx/platform.cpp` | Create the window hidden. CTest sets it to 1. |
| `gfx` | `render_scale` | empty (1) | `NXRT_GFX_RENDER_SCALE` | `src/gfx/nvn/nvn_gpu_texture.cpp` | Test override of the render scale the texture backend uses, read once. Empty: the scale the runtime sets from the play settings. |
| `gfx` | `residency_test_budget_mb` | `0` | `NXRT_GFX_RESIDENCY_TEST_BUDGET_MB` | `src/gfx/nvn/nvn_gpu_texture.cpp` | Test aid: `residency` sees a budget of this many MiB (when smaller than the real one), with the process' real use, to try a smaller card's pressure. `0`: the real budget. |
| `gfx` | `validation` | `true` in debug builds, `false` otherwise | `NXRT_GFX_VALIDATION` | `src/gfx/vk_device.cpp` | Load VK_LAYER_KHRONOS_validation (with synchronization validation) and count what it reports. Needs the Vulkan SDK; without the layer a warning is logged and the run goes on. |
| `memory` | `test_ram_gb` | `0` | `NXRT_MEMORY_TEST_RAM_GB` | `src/mem/memory.cpp` | Test aid: `scale_limits` sizes for this many GiB of RAM instead of the PC's. `0`: the real RAM. |
| `nvn` | `astc_gpu_fail_test` | `false` | `NXRT_NVN_ASTC_GPU_FAIL_TEST` | `src/gfx/nvn/nvn_astc_gpu.cpp` | Test aid: the self-test of `[gfx] astc_gpu` fails, so the run takes the fallback of a device that cannot use it (the CPU transcoder). |
| `nvn` | `astc_gpu_probe` | `` | `NXRT_NVN_ASTC_GPU_PROBE` | `src/gfx/nvn/nvn_astc_gpu.cpp` | Test aid for `[gfx] astc_gpu`: a folder of `astc_*_<w>x<h>_<bw>x<bh>_<srgb>.bin` files (level 0 of a texture, as `[nvn] dump_astc` writes them). After the self-test each is decoded and encoded on the GPU; the texels go to `<file>.gpu.rgba`, the blocks to `<file>.gpu.bc7` and `<file>.gpu.bc1`, the GPU time of each pass to the log (`probe: ...`), and the process ends. The quality figures of `astc_gpu` are these files against the CPU decoder and bc7e. |
| `nvn` | `astc_gpu_slow` | `1` | `NXRT_NVN_ASTC_GPU_SLOW` | `src/gfx/nvn/nvn_astc_gpu.cpp` | Test aid: the budget, the bands and the `auto` cache choice of `[gfx] astc_gpu` see a GPU this many times slower than the one measured (20: nearly every texture is queued, cut into 64 KiB-texel bands and stored). |
| `nvn` | `test_throw_every` | `0` | `NXRT_NVN_TEST_THROW_EVERY` | `src/gfx/nvn/nvn_gpu.cpp` | Tests only: every Nth recorded submission and every Nth present throws `std::bad_alloc` on the render thread, to check that a failed render job costs one frame (an empty submission still signals its serial; the present counter is released) and nothing hangs. `0` = off. |
| `nvn` | `tex_prep_verify` | `false` | `NXRT_NVN_TEX_PREP_VERIFY` | `src/gfx/nvn/nvn_texprep.cpp` | Test aid: every background result is compared with a fresh preparation on the render thread; a difference is logged as an error and the fresh data is used. |
| `play` | `selftest` | empty | `NXRT_PLAY_SELFTEST` | `src/gfx/play/play_selftest.h` | Window self-test script for the oracles (steps are listed in that header). |
| `sched` | `cpu_limit` | `0` | `NXRT_SCHED_CPU_LIMIT` | `src/kernel/cpu_limit.cpp` | **Potato mode for tests**: N > 0 holds the whole process to N physical cores (process affinity, set at start before any thread pool exists), so a fast PC runs the game as a small one would. The runtime's own pools (texture preparation, pipeline compiles and prewarm, the movie decoder, BC1 / BC7 work) and its automatic choices (`[nvn] replay_threads = auto`, `gpl_cold = auto`) are sized from the cores and threads kept, not the machine's. The console core model then picks its cores from those. The log names the processors kept. Only processor group 0 is used. `0`: off, nothing changes. docs/PERF_ROUTES.md "Potato mode". |
| `sched` | `cpu_limit_cores` | `fast` | `NXRT_SCHED_CPU_LIMIT_CORES` | `src/kernel/cpu_limit.cpp` | With `cpu_limit`: `fast` takes the fastest cores first (P-cores on a hybrid CPU), `slow` the slowest first (E-cores: closer to an older desktop CPU's per-core speed). |
| `sched` | `cpu_limit_smt` | `true` | `NXRT_SCHED_CPU_LIMIT_SMT` | `src/kernel/cpu_limit.cpp` | With `cpu_limit`: `true` keeps both hardware threads of each core (a 4-core / 8-thread CPU); `false` one per core (4 cores / 4 threads). |

## Bring-up and console emulation internals

Answers to services and SVCs the game rarely needs, kept for new games and bring-up.

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `eh` | `call_what` | `true` | `NXRT_EH_CALL_WHAT` | `src/eh/unwind.cpp` | The uncaught-exception report calls `what()` of exception types derived from `std::exception` (a guest call). `false` prints the type only. |
| `hle` | `count_calls` | `false` | `NXRT_HLE_COUNT_CALLS` | `src/core/dispatch.cpp` | Count the calls of every implemented HLE function (the overlay's call list). Off by default: every calling thread writes the same counter, which cost 2.5% of Fortune's Weave's main thread. Logging stubs are always counted. |
| `ipc` | `stub_result` | `0xBCBD5` | `NXRT_IPC_STUB_RESULT` | `src/ipc/stub.cpp`, `src/ipc/ipc.cpp` | Result every stub-service command and every unknown command of a real service answers (logged at Warn once per command). `0` answers success with an empty reply (bring-up probe only: the guest then reads zeros and gets no objects). Pokopia does not need it: see IPC_ANSWERS.md. |
| `nvn` | `accept_unlinked` | `true` | `NXRT_NVN_ACCEPT_UNLINKED` | `src/gfx/nvn/api_program.cpp` | `nvnProgramSetShaders` returns success for a program whose shader block is missing from the shader cache (the program stays unlinked, its draws are skipped). `false` returns failure, which makes the game rebuild that shader on every bind. Read once. |
| `nvn` | `cmdmem_callback` | `true` | `NXRT_NVN_CMDMEM_CALLBACK` | `src/gfx/nvn/api_cmdbuf.cpp` | A recording that runs out of the command or control memory the game added (the console usage is modelled per record) calls the game's command buffer memory callback, on the recording thread after the NVN call, so the game adds memory itself. `false` never calls it: such lists go in the buffer's overflow ring. Read once. |
| `nvn` | `stat_counters` | `always` | `NXRT_NVN_STAT_COUNTERS` | `src/gfx/nvn/nvn_replay.cpp` | GPU statistics counters the runtime does not implement (input vertices and primitives, shader invocations, clipper counts: every `ReportCounter` type except samples passed, primitives generated, feedback primitives written and timestamps) are reported as 1. `always` (default): written at every report. `once`: written to each address once and not again; the game asks for the whole set about 45 times per frame, so this saves about 30 us of render thread time per frame, but a game that clears such an address and waits for it to become non-zero would hang. |
| `nvn` | `unknown` | `stub` | `NXRT_NVN_UNKNOWN` | `src/gfx/nvn/nvn_loader.cpp` | Answer to an NVN name that is not in the table: `stub` hands out a logging stub (logged as UNKNOWN NVN PROC), `null` returns null. |
| `play` | `game_base` | `0x7100000000` | `NXRT_PLAY_GAME_BASE` | `src/gfx/play/play.cpp` | Base of the game's main module (hook addresses). |
| `sched` | `app_cores` | `0` (3 on Switch 1, 6 on Switch 2) | `NXRT_SCHED_APP_CORES` | `src/kernel/thread.cpp`, `svc_info.cpp`, `sched.cpp` | Experiment: the number of cores the process is told it has (GetInfo CoreMask, valid core numbers), 1 to 16. Cores past the host's physical cores get SMT siblings as ideal processors. fefw does not size anything from it (notes/threads.md). |
| `sched` | `core_number_at` | empty | `NXRT_SCHED_CORE_NUMBER_AT` | `src/kernel/thread_diag.cpp` | Experiment: `<return address>:<core>` (hex address): nn::os::GetCurrentCoreNumber called from there answers `<core>`. fefw `0x710197d0d8:5` gives its Basic job pool a fifth worker (no fps change, notes/threads.md). |

## Not used by Fortune's Weave

Read by the shared runtime for the games it came from (Metroid Prime Remastered's frame-step hooks). Fortune's Weave registers none of these hooks, so these keys change nothing in the game here (`[time] csv` still writes a file with only its header line).

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `time` | `csv` | empty | `NXRT_TIME_CSV` | `src/timestep/timestep.cpp` | Write one line per frame: frame, host time, measured elapsed, step, sum of steps, movie frames delivered, render-timing clock. |
| `time` | `fix_budget` | `true` | `NXRT_TIME_FIX_BUDGET` | `src/timestep/timestep.cpp` | The 14 ms background-work budget after the tick scales with the step. |
| `time` | `fix_friction` | `true` | `NXRT_TIME_FIX_FRICTION` | `src/timestep/timestep.cpp` | Scale the in-air walk friction constant (3.5 per 1/60 s) of `CPlayerMP1::GetDampedClampedVelocityWR` by the step. |
| `time` | `fix_render_timings` | `true` | `NXRT_TIME_FIX_RENDER_TIMINGS` | `src/timestep/timestep.cpp` | `NRenderUtilMPT::TickRenderTimings` (texture scroll, UV animation, water) advances by the step instead of one frame per call. |
| `time` | `fix_streaming` | `true` | `NXRT_TIME_FIX_STREAMING` | `src/timestep/timestep.cpp` | Texture streaming ages its entries by the step instead of 1/60. |
| `time` | `fix_stuck_tracker` | `true` | `NXRT_TIME_FIX_STUCK_TRACKER` | `src/timestep/timestep.cpp` | The player's stuck tracker samples once per 1/60 s of game time instead of once per tick. Above 60 ticks per second, its 20-sample window was too short, so the top of a jump counted as stuck and the vertical speed was zeroed for one frame. |
| `time` | `game_base` | `0x7100000000` | `NXRT_TIME_GAME_BASE` | `src/timestep/timestep.cpp` | Guest address of the main module (the hooks are keyed by it). |
| `time` | `log_every` | `0` | `NXRT_TIME_LOG_EVERY` | `src/timestep/timestep.cpp` | One log line of frame statistics every N frames (0 = off). |
| `time` | `max_rate` | `480` | `NXRT_TIME_MAX_RATE` | `src/timestep/timestep.cpp` | `real` mode: the step is never shorter than 1/max_rate, and with `pace` a frame is held until then. This is also the cap of an unlimited frame rate: the game's logic never runs faster than this. |
| `time` | `min_rate` | `30` | `NXRT_TIME_MIN_RATE` | `src/timestep/timestep.cpp` | `real` mode: the step is never longer than 1/min_rate. A slower frame makes the game run in slow motion instead of taking one huge step. |
| `time` | `mode` | `real` | `NXRT_TIME_MODE` | `src/timestep/timestep.cpp` | Frame step the game runs: `real` (measured frame time, clamped and smoothed), `fixed` (1/`rate` and the frame is held to it: the 60 Hz lock) or `off` (the game's own 1/60 per call). Needs the lifted game built with the S11 sites in `recomp/games/mpr/main.sites`. |
| `time` | `movie_max` | `0.5` | `NXRT_TIME_MOVIE_MAX` | `src/timestep/timestep.cpp` | Longest delta handed to the movie list in one call, seconds. |
| `time` | `movie_real` | `true` | `NXRT_TIME_MOVIE_REAL` | `src/timestep/timestep.cpp` | The movie list's clock is real elapsed time (up to `movie_max` per call) instead of the game's step. |
| `time` | `off_rate` | `0` | `NXRT_TIME_OFF_RATE` | `src/timestep/timestep.cpp` | `off` mode only: hold the frame to this rate and keep the retail 1/60 step. A diagnostic: the game then runs `off_rate / 60` times faster. |
| `time` | `pace` | `true` | `NXRT_TIME_PACE` | `src/timestep/timestep.cpp` | Hold the frame in the Update hook until the shortest step the mode allows has passed. |
| `time` | `rate` | `60` | `NXRT_TIME_RATE` | `src/timestep/timestep.cpp` | Steps per second in `fixed` mode (10 to 1000). |
| `time` | `smooth` | `4` | `NXRT_TIME_SMOOTH` | `src/timestep/timestep.cpp` | `real` mode: the step is the mean of the last N frame times (1 = raw, 64 at most); a frame more than 50 % away from the mean restarts the window. |

## Test tooling keys (`[test]`, work area S5)

All off by default; details in `include/nxrt/tt.h` and `docs/S5.md`. Environment variable = `NXRT_TEST_<KEY>`.

| Section | Key | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|
| `test` | `script` | empty | `NXRT_TEST_SCRIPT` | `src/testtools/` | Scripted run (`.nxs`, grammar in `include/nxrt/tt_script.h`). Exit code 0 pass, 1 fail, 2 usage/parse error, 4 crash, 5 freeze, 6 process ended early, 124 wall timeout. |
| `test` | `enabled` | `false` | `NXRT_TEST_ENABLED` | `src/testtools/` | Turns the test tools on by themselves, without a script, record, replay, deterministic or trace key set. |
| `test` | `crash_kind` | empty | `NXRT_TEST_CRASH_KIND` | `src/testtools/` | `src/diag/crash.cpp`: fail on purpose from a helper thread `crash_after_s` seconds after the crash handler is installed, to check the reports of failures the unhandled-exception filter never sees: `heap` (a double free: STATUS_HEAP_CORRUPTION, 0xC0000374), `abort`, `terminate` (an exception escaping a thread), `purecall`, `invalid_parameter` (the last four end in the C runtime's fail-fast, 0xC0000409). Each writes `ObeliskChamber_crash.txt`; `heap` writes a short heap-free report first and replaces it with the full one. Works without the other test tools. |
| `test` | `crash_after_s` | `30` | `NXRT_TEST_CRASH_AFTER_S` | `src/testtools/` | Seconds before `crash_kind` fails. |
| `test` | `regions` | `regions.tsv` next to the script | `NXRT_TEST_REGIONS` | `src/testtools/` | Name table for `@area` / `@warp` (`name<TAB>world guid<TAB>area guid`). |
| `test` | `out` | `testout` | `NXRT_TEST_OUT` | `src/testtools/` | Output folder: `result.json`, `trace.jsonl`, `shots/`. |
| `test` | `deterministic` | `false` | `NXRT_TEST_DETERMINISTIC` | `src/testtools/` | Virtual clock (one frame = `clock_step_ticks`), seeded RNG, fixed wall-clock epoch. |
| `test` | `seed` | `0x5EED5EED` | `NXRT_TEST_SEED` | `src/testtools/` | RNG seed of deterministic mode. |
| `test` | `clock_step_ticks` | `320000` | `NXRT_TEST_CLOCK_STEP_TICKS` | `src/testtools/` | Virtual ticks (19.2 MHz) per frame. |
| `test` | `frame_source` | `hook` | `NXRT_TEST_FRAME_SOURCE` | `src/testtools/` | `hook` (needs `tests/sites/mpr_testtools.sites` in the lifted game), `tick` (`diag_frame_tick`), `svc:N` (a frame every N SVCs, bring-up), `manual` (tests). |
| `test` | `trace` | `<out>/trace.jsonl` | `NXRT_TEST_TRACE` | `src/testtools/` | Per-frame JSON lines; `none` disables. |
| `test` | `record` | empty | `NXRT_TEST_RECORD` | `src/testtools/` | Record the live pad of every frame to this file. |
| `test` | `replay` | empty | `NXRT_TEST_REPLAY` | `src/testtools/` | Feed a recorded input trace from this file. |
| `test` | `replay_exit` | `false` | `NXRT_TEST_REPLAY_EXIT` | `src/testtools/` | With `replay`: `1` ends the run where the recorded input ends. |
| `test` | `hash_regions` | empty | `NXRT_TEST_HASH_REGIONS` | `src/testtools/` | Memory folded into the frame hash: comma list of `0xADDR+0xSIZE` and `module:<name>` (the module's RW pages). |
| `test` | `max_frames` | `0` | `NXRT_TEST_MAX_FRAMES` | `src/testtools/` | Fail the run after this many frames. |
| `test` | `wall_timeout_s` | `900` with a script | `NXRT_TEST_WALL_TIMEOUT_S` | `src/testtools/` | End the run with exit code 124 after this long. |
| `test` | `freeze_exit` | `true` with a script | `NXRT_TEST_FREEZE_EXIT` | `src/testtools/` | A watchdog fire ends the run with exit code 5. |
| `test` | `shot_dir` | `<out>/shots` | `NXRT_TEST_SHOT_DIR` | `src/testtools/` | Where `@shot` writes. |
| `test` | `require_shots` | `false` | `NXRT_TEST_REQUIRE_SHOTS` | `src/testtools/` | A missing screenshot provider fails the run. |
| `test` | `game_base` | `0x7100000000` | `NXRT_TEST_GAME_BASE` | `src/testtools/` | Base of the game's main module (probe and hook addresses). |
| `test` | `warp_wait_loader` | `true` | `NXRT_TEST_WARP_WAIT_LOADER` | `src/testtools/` | `@warp` waits until the game's resource loader thread has been idle for 10 frames in a row before it starts the warp. Warping while the loader still builds assets for the old game instance crashed it in `CParticleStaticRenderState` (S42). `false` warps at once, as before. |
| `test` | `warp_loader_max_ms` | `30000` | `NXRT_TEST_WARP_LOADER_MAX_MS` | `src/testtools/` | How long `@warp` waits for the idle loader, in host milliseconds, before it warps anyway with a warning. |
| `test` | `goto_mirror` | `false` | `NXRT_TEST_GOTO_MIRROR` | `src/testtools/tt_runner.cpp` | Test tooling: flips the stick direction `@goto` steers with (a mirrored camera). |
| `test` | `live` | empty | `NXRT_TEST_LIVE` | `src/testtools/tt_runner.cpp` | Test tooling: a script file polled for more steps once the script has ended (live mode; `<file>.abort` drops pending steps, `<file>.shot` asks for a screenshot). |

## Inherited `controls.ini` sections not used by Fortune's Weave

The play-mode settings code is shared with the games the runtime first ran (Metroid Prime Remastered). It still reads these `controls.ini` keys, but Fortune's Weave has no hooks for them, so they change nothing here. Only `[tweaks] language` is used (the game language, also on the F1 menu).

### Keyboard beam and visor keys (`controls.ini`)

These live in the play-mode file `controls.ini` (key `[play] controls`), not in `nxrt.ini`. The F1 settings page writes the same file.

| Input | Action | What the game does |
|---|---|---|
| `1` | `beam_1` | Power beam |
| `2` | `beam_2` | Wave beam |
| `3` | `beam_3` | Ice beam |
| `4` | `beam_4` | Plasma beam |
| `5` | `visor_1` | Combat visor |
| `6` | `visor_2` | Scan visor |
| `7` | `visor_3` | Thermal visor |
| `8` | `visor_4` | X-ray visor |
| Mouse wheel up / down | `beam_prev` / `beam_next` | Cycle the beams you own, in the order power, wave, ice, plasma. Off when `[mouse] wheel_beams = 0`. |

How it works: the game only knows the Switch pad, so an action is turned into pad buttons by the `[switch]` table. By default `beam_1` to `beam_4` hold X and press the d-pad (up, right, down, left), and `visor_1` to `visor_4` press the d-pad alone (up, right, down, left). The wheel skips beams the player does not have yet. In the menu and map contexts they are switched off (`1` to `8 = none` in `[bindings.menu]` and `[bindings.map]`) and the wheel moves the cursor or the map instead.

To change a key, add a line `Key = action` to `[bindings.all]` (every context) or to one context (`[bindings.gameplay]`, `[bindings.morph]`, `[bindings.scan]`, `[bindings.menu]`, `[bindings.map]`). `Key = none` switches an input off in that context. Key names are SDL scancode names (`Left Ctrl`, `Page Up`, `Mouse1`, `WheelUp`).

`[meta] defaults_rev` records the revision of the factory bindings that the file was written with. The game writes it. A file without the section counts as `0`. When a release adds a new factory binding, the game adds it to an existing `controls.ini` at the next start, but only where that key is still unbound in that context. A key you bound yourself is left alone. A file written before `[meta]` existed has no record of what you removed, so a key you had unbound there gets its new default once. After that, a key you remove stays removed. The first time this happens, the old file is kept next to it as `controls.ini.bak` (an existing `.bak` is never overwritten), and the upgraded file is written at once. The log has one line saying what was added. A file with no `[bindings.*]` section gets the whole factory set and is not rewritten. A revision can also change a factory value (revision 3: `[aim] lock_mode` to `free`). A file that still has the old factory value takes the new one at the same upgrade; any other value stays.

`[mouse] menu_cursor`, default `1`: in menus the mouse works like a pointer: a visible cursor, left click activates (in Pokopia: the selected entry, the pointer does not move the selection), right click goes back, the wheel scrolls. While it is on, the left click drives no binding in the menu and map contexts. The old key `menu_touch` is ignored; a file that still has it loads without a warning and nothing changes.

### Lock-on and camera feel (`controls.ini`, `[aim]` and `[camera]`)

`[aim] lock_mode`, default `free` (it was `classic` before defaults revision 3; a `controls.ini` still on `classic` from an older revision moves to `free` once, and a later choice of `classic` stays). `classic` is the game's own lock-on: the view turns to face the target. `free` starts the lock the same way, then centres the view on the target once. After that the mouse and right stick still turn the view, and the view is held so the locked target stays on screen inside the margin. The gun and reticle stay on the target, and shots home and strafing circle it, as in the normal lock. Releasing the lock returns to normal aim. The scan visor always uses the classic lock. See `docs/S32.md` for details.

`[aim] free_lock_margin`, default `0.15`, range `0` to `0.4`: the share of the screen kept clear along every edge while `lock_mode = free` holds the view. `0` lets the target reach the edge; `0.15` keeps it in the middle 70 percent.

`[camera] gun_drives_view`, default `1`. `1` is the game's own behaviour: the arm cannon is fixed to the view, so its idle drift, walking bob and landing dip move the whole view. `0` makes the view follow only the mouse and the stick. Those movements move the gun on screen instead, and the view stays still. Takes effect at once, no restart needed. Set it from the F1 page or the launcher, where it shows as "Steady view" (ticked means `0`).

Checked in a real game run with `tools/test/keys_check.py` (warp to `tallon_canyon_cavern`, grant the other beams and visors, press each key and read the game's own beam and visor numbers): `1` to `4` give power, wave, ice and plasma, the wheel steps wave, ice, wave, and `5` to `8` give combat, scan, thermal and x-ray.

### Start-up and menus (`controls.ini`, `[tweaks]`)

All off by default; with them off the game starts and plays as it always did. They are on the F1 page (Extras tab, "Start-up and menus") and on the launcher's Extras tab. See `docs/S46.md`.

`[tweaks] skip_intro`, default `0`. `1` skips the opening cutscene of a new game (the gunship landing on the Frigate Orpheon) without a key press. It uses the game's own cutscene skip: in the Exterior Docking Hangar the cutscene counts as skippable, and the skip button is pressed for the game the moment the game accepts it (about two seconds in), then the game fades out and jumps to the state the end of the cutscene leaves. Other cutscenes play as usual. Takes effect at the next new game.

`[tweaks] skip_boot_logos`, default `0`. `1` ends the title's 14 second intro movie (the logo forming) as soon as it starts, so the title screen with "press start" comes up at once.

`[tweaks] language`, default `auto`. The game's language: `auto` uses the Windows display language when the game has it, else English; a name such as `French` or `LatinAmericanSpanish` picks one (names as in `[system] language`). The launcher's Settings page (Language) and the F1 menu's Game tab set it. `[system] language` in the game ini wins over it. Applies at the next start.

`[tweaks] fast_menus`, default `0`, and `[tweaks] menu_speed`, default `2`, range `1` to `4`. With `fast_menus = 1` the front end (title, main menu, save slots, difficulty, options, extras) runs its clock `menu_speed` times faster: its animations, fades, waits and the attract-mode timer. The transition movies between the title, the main menu and Extras are cut after 1/`menu_speed` of their length. The looping movies behind the menus, their sound and the game itself keep their speed. `menu_speed` is read only while `fast_menus` is on. Applies at once.

### Glow colour (`controls.ini`, `[tweaks]`)

`[tweaks] glow_color`, default `off`: `off` keeps the game's colours. `R,G,B` (0 to 255 each, as a colour picker shows them) recolours the glows of Samus's equipment: the morph ball's glowing stripes, inner glow, boost glow, trail and light, the arm cannon's charge glow and lit panels, and the suit's lights (the visor glow and the small lights on the chest, belt, knees and shins, on all four suits, from their glow maps). The colour multiplies the game's glow, so the ball's white glow takes it exactly, the charge's yellow mixes with it (magenta gives a pink-red charge), and a darker colour gives a dimmer glow. The morph ball's shell keeps its colours. The cannon's panels and the suit's lights keep the game's brightness and take the setting's hue, for every beam. Their glow textures are recoloured as the game uploads them, which takes about a second in the background. A change applies at once, with no restart. Details in `docs/S44.md`.

`[tweaks] suit_glow`, `ball_glow` and `gun_glow`, default `auto`: `auto` follows `glow_color`, `off` keeps the game's colour for that part even when `glow_color` is set, and `R,G,B` gives the part its own colour.

The launcher's Tweaks tab and the F1 page's Tweaks tab have the switch, three sliders with a colour swatch, a Reset button that goes back to the game's colours, and the per-part choice. The F1 page shows the colour in the game while the sliders move; Apply and save keeps it.

`NXRT_GLOW_TEST_FILE` (environment, test aid): a file of `[tweaks]` lines. When it changes, its values replace the saved ones in the running game (checked twice a second).

`NXRT_GLOW_LOG_TEXTURES` (environment, discovery aid): `1` logs the identity (tail hash) of every sRGB ASTC texture the glow's texture hook sees, once each, while a glow colour is on. `WxH,WxH,...` also claims every texture of those sizes under a numbered discovery id without changing it, so the runtime's `edited by the host (id ...)` lines match each texture id to its tail. See `docs/S44.md`.

`NXRT_GLOW_TEST_FILL` (environment, test aid): `1` paints every glow texture texel in the glow colour at full strength, to show whether a texture reaches the screen.

### Suit and arm cannon colour (`controls.ini`, `[tweaks]`)

`[tweaks] suit_color`, default `off`: `off` keeps the game's paint. `R,G,B` (0 to 255 each) repaints Samus's suit in that colour, anything from black to white, keeping the shading and detail of the game's textures. The morph ball and the spider ball follow it. The visor, the lights painted on the suit and the glow keep their colours (the glow has `glow_color`).

`[tweaks] gun_color`, default `off`: the same for the arm cannon's shell (first person, every suit and beam).

Both are on the launcher's Tweaks tab and the F1 page's Tweaks tab (a switch, three sliders and a swatch each, and "Reset the paint"). A change shows in the game about a quarter of a second after the slider stops; the textures are repainted in the background (about 0.1 to 0.15 s per texture). Details in `docs/S45.md`.

`NXRT_TINT_TEST_FILE` (environment, test aid): a file of `[tweaks]` lines (`suit_color = ...`, `gun_color = ...`). When it changes, its values replace the saved ones in the running game (checked twice a second).

`[pad] ball_orbit`, default `2`, range `0` to `6`: how fast, in radians per second, the right stick turns the morph ball camera around the ball at full deflection. `0` turns the stick off and leaves the mouse on. `[mouse] ball_camera = 0` turns both off.
`[mouse] ball_camera`, default `1`: in the morph ball, the mouse and the right stick turn the camera around the ball. Moving the mouse left or right puts the camera on another side of the ball, and it stays there; the ball then rolls in the direction you see. Moving the mouse up or down raises or lowers the camera, between just above the floor and almost overhead. The vertical part goes back to normal when you leave the ball. Rooms with a fixed or scripted camera keep it. `0` gives you the game's own camera, which the mouse does not move. Details in `docs/S48.md`.
`[mouse] ball_sensitivity`, default `2`, range `0.1` to `20`: how fast the mouse turns the morph ball camera, on the same Source engine scale as the settings page (2 is the same speed as the default aim). It sets both directions. Older files with `morph_yaw` and `morph_pitch` (radians per count) still load. A vertical speed of its own can be kept by putting `morph_pitch = <radians per count>` after `ball_sensitivity`; the game writes it that way when the two differ.

`quality_preset` (`switch2`, `high`, `ultra`, `custom`) and `view_distance` (1.0 to 4.0), live, shown on the F1 Graphics page for games with quality hooks (Pokopia). Picking a preset sets `view_distance`, `lod_bias` and `anisotropy` together (Switch 2: x1, 0, game; High: x1.5, -0.5, 8; Ultra: x2, -1.0, 16); changing one of them afterwards makes it `custom`. Pokopia's view distance multiplies the far clip of the scene cameras when their projection is built (`pkp_quality.cpp`). `[pkp] quality_preset` / `view_distance` in the ini or the environment win over these.
New self-test steps (`NXRT_PLAY_SELFTEST`, see `play_selftest.h`). `gate:NAME` holds the script until the file `selftest_NAME` exists in the working folder. The file is then deleted and the script goes on. `report[:label]` logs the window mode, pixel size, focus and frame count.

## Sample nxrt.ini (runtime defaults, partial)

Every key at its default value. Lines starting with `;` are comments.

```ini
; nxrt.ini with every key at its default value.
; An environment variable with the same name overrides each value.

[log]
path = nxrt.log
level = info

[memory]
heap_gb = 6
limit_gb = 8
poll_ms = 250

[diag]
watchdog_seconds = 10

[sched]
console_cores = true
host_cpus =

[svc]
unknown_log_limit = 100

[process]
pid = 0x51
entropy_seed = 0x1234567890ABCDEF
system_resource_size = 0
program_id = 0

[threads]
host_stack_mb = 64
[am]
; resolution =  (empty: the default for the operation mode, see CONFIG.md)
operation_mode = docked

[audio]
sink = auto              ; auto (XAudio2, null sink when no device), xaudio2, paced (simulated device), null
; volume = 1.0           ; master volume 0.0 .. 2.0 (XAudio2; above 1.0 a limited boost)
; device = default       ; default, an endpoint id, or part of a device name
; wav_dump = game.wav    ; also write everything the game plays to a WAV file
[media]
movie = mf               ; mf: movies on Media Foundation, off: the library in subsdk0 (no movies)

[title]
program_id = 0x010012101468C000
name = Metroid Prime Remastered
display_version = 1.0.0
; supported_languages =  (empty: the 13 retail languages)
; save_owner_id =  (unset: follows program_id)
account_save_size = 4194304
account_save_journal = 1048576
device_save_size = 0
device_save_journal = 0
cache_save_size = 0
cache_save_journal = 0
main_thread_stack = 1048576
main_thread_priority = 44
main_thread_core = 0

[system]
language = AmericanEnglish
; region =  (empty: USA)
firmware = 12.1.0
nickname = nxrt

[account]
nickname = Samus
; uid =  (empty: the built-in local user id)

[fs]
romfs = game/romfs
; save_dir =  (empty: %APPDATA%\MPRRecomp\save)
mods = mods

[aoc]
dir = game/dlc

[fatal]
; report_path is not listed: once set in the ini, even empty, it replaces the default report file.
terminate = true

[net]
offline = true

[pl]
; font_dir =  (empty: the default search folders)

[time]
zone = host
```
