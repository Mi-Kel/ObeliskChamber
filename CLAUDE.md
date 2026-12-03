# CLAUDE.md: briefing for Claude Code sessions on ObeliskChamber

Read this before proposing or changing anything. It says what the project is, the rules, where the time goes, what has already been tried and measured, and which directions are still open. Numbers are dated; re-measure before relying on an old one.

**ObeliskChamber** is a PC port, by static recompilation, of Fire Emblem: Fortune's Weave. ARM64 game code is lifted to C++ (`recomp/`), linked against a Windows runtime (`runtime/`) that emulates the console's OS services and translates NVN graphics to Vulkan. Players build the game code locally from their own copy of the game.

**How to work here:**
- Check every idea against "Tried" below first. Propose a tried idea again only with a reason the earlier measurement doesn't cover.
- Every new behaviour goes behind a switch, off by default, with an A/B ("How to measure"). No gain means it doesn't merge, and its switch is removed later.
- Start from "Explore first" when looking for new work.

## 1. Rules (non-negotiable)
- **Nothing from the game in the repo:** no game files, dumped shaders, decompiled game code, assets or text. Native code we write ourselves is fine. Game addresses already in `recomp/games/fefw` (hot.txt, inline.txt) are the existing exception; don't add game data beyond that kind.
- **Credit** any technique taken from another project in the commit, the PR and the code comment. Read others' code only where its license allows; from closed-source projects take ideas only, never code, and never decompile their binaries.
- **Switch + A/B:** off by default, measured, merged only on a gain. Remove the switches of ideas that didn't gain.
- **No `-march=native` in release builds.** Consider AMD and Intel GPUs: say what a change does on each, or keep it vendor-gated.
- **Git:** never force-push or delete remote branches; never amend pushed commits. No @-mentions in GitHub text. Don't post on issues (draft the text for the owner); PR comments are fine. The owner merges the PRs made for this repo, so every PR must be safe to merge as it stands.
- **Each PR gets a reviewer pass** (a separate read-only agent), and its findings are verified before reporting.
- **Reports:** say when a log wasn't read in full, and give numbers with the runs and ranges behind them.

## 2. Machines and where the time goes
| Machine | Hardware | Role |
|---|---|---|
| Desktop | i7-13700K, RTX 3090 Ti, 4K display | Main target; 4K GPU work |
| Laptop | i7-10870H, RTX 3070 Laptop, 16 GB | Unattended A/B suites, 2560x1440 output |

**Measured state (dates matter: older numbers predate many changes):**
- **Main thread (desktop, Nov 14, heavy map):** the ceiling in heavy scenes. It runs about 85% of an 11.4 ms frame and waits about 11% on its own worker jobs. Worker pools are mostly idle (Basic 0.72 of 4 busy, GFX 0.01 of 5). Of its game time, PhysX ray casts are 5.8% and occlusion culling 1.6%. Native culling tests have since taken 2–4% off its CPU time per frame.
- **Draw count sets the frame rate:** the same session ran 1,400 draws at 113 fps and 2,900 draws at 88 fps. Render scale 100% → 50% only went 72–78 → 88 fps, so the GPU wasn't the limit at 50%.
- **Render thread:** replay 6.0–7.3 ms at about 2,560 draws (Nov 21). `begin_draw` is 58.8% with callees, `build_set` 28.6%, `resolve_read` 12.9%; the set cache hits 21–24%. No single per-draw stage dominates. Binds are about 36,750 a frame, 28% of them repeats.
- **GPU at 4K DLAA (desktop, 0.3.1):** about 11 ms of command lists. The lighting pass `6385c299` is 1.87 ms (1.36 ms with the p1b5 shader edit, measured with a replaced shader; not shipped yet). About 1.7 ms goes between passes. Light-culling compute `ee541a5d` is 0.92 ms and DLSS 1.23 ms. In the shadow pass the SMs are about 95% idle.
- **Laptop route (Nov 28, taau, 2560x1440 from 640x360):** areas 1 and 5 are CPU-heavy (about 82–84 fps, replay 7.4–7.5 ms); the other areas run 160–235 fps.
- **Laptop, uncapped, usual route (Nov 29, master; a measurement-only A/B run, two runs a side):**
  - **Game threads waiting on the GPU** (`nvn.gpu: sync waits`): in the CPU-heavy areas 1 and 5 (about 80 fps) only 0.3–0.5 ms a frame; in the GPU-bound areas 2, 4 and 6 (150–196 fps) about 1.1 ms a frame. Overlapping frames (explore 5) has little to win in the scenes where the CPU is the limit.
  - **Main thread blocked 18–22% of the time in area 1** (`[kernel] occupancy`), almost all of it waits on an address (job joins, by the occupancy split). While it waits, about 1 of 4 Basic workers and 1 of 5 GFX workers are busy. That is more than the Nov 14 desktop figure (11%).
  - **Draws in an area-1 frame** (`[nvn] census_sec`, one frame of 2,281 draws in the plain run): at least 1,189 (52%) are depth-only. 503 go into the 2048x2048 shadow map (one fragment shader alone has 400 draws over 6 passes, likely the same objects drawn into each cascade), and 660 into a 1280x720 depth target (573 of them one shader). 38 census lines were cut by the log's repeat limit, so the colour passes are under-counted.
  - **Render thread there** (`[nvn] replay_stats`): 8.0–8.5 ms a frame at about 1,650 draws, averaged over 600 frames in the instrumented run (with the stats' own overhead; a different run and more frames than the census frame above). Per draw: descriptor sets 1.5 µs, held-result checks 0.7, preparation 0.6, vertex buffers 0.4. Sets are cached 20%; binds 27–29% repeats.
- **2-hour soak (laptop, Nov 28, master 5f991b6):** flat over the session. Walk scenes held 59.1–59.4 fps with 1% lows of 43.6–46.0. Heap commit reached 5,205 MiB by minute 40 and stayed; 3,653 MiB was in RAM at the end. The working set peaked at 7,468 MiB. 1,018 hitches over the 2 hours (about 170 per 20 minutes), mostly at loads: file reads plus staging, and pool copies; 166 of them had no tracked cause.

## 3. Tried — don't propose again without a new reason
Switches of ideas that weren't merged (`zero_skip`, `NX_FP_FAST`, `fp_byval`, `cpu_small`, the feedback-loop layout, `heap_pretouch`) are not in master's code; their branches hold them. The no-gain switches `wake_after_unlock`, `per_object_wakes` and `prep_ahead` were removed from master (Dec 2026); git history holds them.

| Idea | Result |
|---|---|
| Barrier diet rounds 1–2 (full barriers 144 → 92 a frame) | No GPU time change on NVIDIA |
| `prep_ahead` (pass breaks 81 → 63) | GPU 9.74 vs 9.80 ms at 4K |
| Compute-shader storage-buffer copies (`cs_ssbo_readonly` and related switches) | 11.39 vs 11.33 ms GPU |
| Submit every 50 draws (#245) | Worse: GPU busy 5.41 → 5.99 ms, render thread +10% |
| Split long submissions inside passes (#242) | No gain (Intel UHD 630: 5.4 vs 5.3 fps); not merged |
| Unified image layouts step 1 (#247) | Within noise (step 2, dropping barriers, untested) |
| Feedback-loop layout extension (G4) | No gain; pictures differed run to run |
| `image_format_lists` | Within noise on NVIDIA; opt-in for AMD |
| Light-culling shader with `subgroupOr` | No gain on the laptop or at 4K |
| Shader-side: relax_exact, no_unroll, spirv-opt on translated shaders | No gain; NVIDIA's compiler absorbs translator overhead |
| `dispatch_barriers = tracked_draws` | Render thread −1.9 to +2.5%, noise |
| Kernel `wake_after_unlock`, `per_object_wakes` | Within ±1% |
| `[sched] high_qos` (power throttling off) | +0.4%, ranges overlap |
| Precise waits (WaitForAddress paths) | No gain |
| RomFS open cache outside the lock | No gain |
| Pass FP arguments by value (fp_byval); "cpu_small" | No gain; inconclusive |
| `[memory] zero_skip` | No clear fps gain; RAM saving not confirmed |
| `heap_pretouch` (#241): read lazily committed heap ahead | 13 loads 15.39 vs 15.09 s, runs overlap: no gain; not merged |
| `loading_draws` (#229) | Big load 4.00 vs 4.03 s |
| Registers as named locals (xregs, vregs, x0–x7, SP) | Larger code from host spills (+27% on the hottest function) |
| `preserve_none` calling convention | +0.4% static only |
| NX_FP_FAST fast vector conversions (exact) | −3.8 to +0.4% fps by area: no gain |
| JCC-erratum padding; back-end -O3 | Within noise |
| Ring rewind (B3) | No gain; switch being removed (#257) |
| Quality = Handheld (#39) | Draw count unchanged, no fps gain (kept as a player quality option; don't remove it) |
| Merge back-to-back barrier calls (#260) | `safe`: 25% of calls merged, GPU 5.67 vs 5.63 ms, no gain. `images`: wrong picture (torch-lit dungeon darker). Not merged |
| Release freed heap pages to Windows (#262) | Saves about 0.75 GB heap in RAM over 2 h, but +50% page faults per load and slower loads; without the trim it saves nothing on a 16 GB PC. Not merged; the switch lives only on branch `claude/release-freed`, kept for an 8 GB test |
| `[gfx] async_compute` (#253) on the graphics family: ASTC transcodes on a second queue of the frame's family | Desktop, save 009, 5 runs a side (Dec 2): mean fps −1.1%, 1% low 63.7 → 69.7 with overlapping ranges (61.8–64.0 vs 63.2–73.7): no clear gain (the earlier 3-run +15% in the 0.3.4 notes didn't hold up). The wrong colours and gray textures seen in some on-runs were stale descriptor sets in the async contexts, fixed by #297 (0 bad in 20 runs after). On the compute-only family instead (`[gfx] async_family = compute`, #300): 1% low 61.7 → 69.2 (+12.2%, ranges apart), mean +0.7%, GPU time unchanged (desktop, Dec 3, 5 a side): a gain, so not a dead end; AMD and Intel not measured |
| `[nvn] compute_memo` (#4): skip a compute dispatch whose inputs match the last frame's | Never engages: 0 of 36,000 dispatches skipped (desktop, Dec 3, 5 runs a side); the first dispatch's key differs every frame. Replay +1.6% from the checks |
| Multi-threaded render thread | Rejected: weeks of work, capped by the main thread |
| ThinLTO for players; flat call table into the SDK | Not possible with zig 0.17; about 0 calls |

**Worked (already merged, don't redo):** G2 async ASTC transcode (1% low +10.1% desktop), S1 build all pipelines ahead, kind pools (render thread −1 to −4.5%), defrag with thresholds, RomFS scan on threads and prescan (first frame 6.81 → 4.72 s), render trims B1/B2, native culling, write-watch coalescing (−23% faults), runtime PGO in releases (about −10% render thread), Stephen Jayakar's CPU work (main thread about −25% on his PC), 0.3.0 texture streaming and tracked barriers.

**Promising but unfinished:** dropping NaN checks gave the CPU-heavy areas +5.0% and +5.9% mean fps (1% low +4.0% and +3.0%). That was a timing-only build that ignored correctness. A per-function analysis of where NaN can't matter is the open step.

## 4. In flight (leave these to their owners)
PR #259 lighting fake loops (laptop at full render size: GPU −2.7% uncapped, −1.6% at a 60 fps cap; screenshots match at the cap), #261 DLSS writes into the output (direct path at true DLAA 1440p, GPU −0.7%, fps within noise; the first fade-in screenshot after a load is brighter, to check at 4K on the desktop). Also planned: hazard tracker on unified layouts, async compute chains, light-loop scalarisation, lighting variants per tile, native PhysX ray cast, csregs, game-code PGO, packed RomFS, an upload command buffer. Pick something else unless asked.

## 5. Explore first: directions we have barely touched
Ranked by how much the evidence points at them. Each comes with what to measure before writing code.

1. **Do less work, not cheaper work: draws that can be skipped or merged.** Frame rate follows draw count (section 2), but almost all our work made each draw cheaper.
   - *First numbers (Nov 29, section 2):* over half of a heavy frame's draws are depth-only (shadow cascades and a depth pre-pass).
   - *Measure next:* per-frame draw histograms by pipeline, render target and pass, from the replay. How many draws per frame are identical in state and resources to one earlier in the frame? How many are offscreen or fully occluded, or shadow-cascade draws repeated across cascades? How many bind only state that changes nothing?
   - *Then:* skip draws proven invisible, or merge runs of same-state draws into fewer, larger Vulkan draws (indirect or multi-draw). Exactness is key: compare screenshots.
2. **The main thread's frame as a whole.** It is the ceiling, yet our work there was per instruction (lifter) or per hot function (native culling).
   - *Measure:* a fresh uncapped sampling profile of master on the desktop, grouped by game system rather than function. Count how often per frame each system runs, and how much of its output changes between frames.
   - *Then:* work the game does every frame whose result rarely changes (caching or skipping across frames), and frame-rate-tied work it repeats at 120 fps that it did at 60.
3. **Main waiting on its own workers (11% of its frame on the desktop, Nov 14; 18–22% in the laptop's area 1, Nov 29).** We tested wake tweaks, not the shape of the wait.
   - *Measure:* for each wait, which job it waits on, how long that job ran, and how long it sat queued before a worker picked it up.
   - *Then:* if the queue time dominates, look at worker wake latency and placement. If the run time dominates, look at making that job native or splitting it.
4. **Whole-program changes in the lifter, not per-instruction ones.**
   - *Candidates:* devirtualising hot indirect calls behind a guard (compare the target, call directly), inlining across lifted functions at hot call sites chosen from profile call-edge counts (today `inline.txt` is a hand-made list), and dropping register-file stores that no caller reads.
   - *Measure first:* indirect-call target counts per call site (how many sites have one dominant target), and call-edge counts from the PGO profile.
5. **Frame structure: overlapping frames.** The game waits on the GPU fence, and our replay runs later.
   - *Measured on the laptop (Nov 29, section 2):* 0.3–0.5 ms a frame where the CPU is the limit, so little to win there. The desktop at 4K is not measured yet: check it before building anything.
   - *Then:* let the wait return early and wait for real only before the game reuses something the GPU still reads (another port uses hooks like this; idea only).
6. **The idle GPU in the shadow pass.** SMs are about 95% idle there. Async compute chains are planned (section 4), but nothing has looked at the pass itself.
   - *Look at:* raster-bound causes (tiny triangles, depth-only bandwidth, many small draws). A variant shader or state change could fix them, or the pass could be merged with other work.
7. **Memory traffic and the TLB.** Lifted code is large, and the heap working set is about 4–7 GB.
   - *Measure:* iTLB and dTLB miss rates and front-end stalls (VTune or uProf) on the main thread.
   - *Then:* hot/cold splitting of lifted functions beyond the hot.txt ordering, and large pages for the hot code section where the privilege is available (opt-in).
8. **Load and hitch work not tried yet.**
   - An I/O recorder (every open and read with times), so loads can be prefetched in order.
   - Whether sound archive loads are among the load hitches.
   - What the 166 hitches of the 2-hour soak with no tracked cause have in common (a cause we don't count yet).

## 6. How to measure
- **A/B tool:** `tools/perf/ab_run.ps1` (`-A`/`-B` environment strings, `-Runs`, `-Warmup`, a route `.tt`), then `tools/perf/perf_report.py` for per-scene mean fps, 1% low, worst frame, hitches and render-thread replay. Routes and scene meanings are in `docs/PERF_ROUTES.md`.
- **GPU-bound A/B:** uncap with `NXRT_FEFW_FPS120=1;NXRT_FEFW_FPS240=1`. Use `NXRT_PROF_GPU_STATS=300` for GPU busy time, pass ends and barriers.
- **Log lines that matter:** the 10 s hitch summary and per-hitch lines, `load: load N` lines (time and page faults per load). Off by default, turn on when needed: `nvn.census` (memory, `[diag] load_census = 1`; it runs 1,200 presents after each load ends (about 10–20 s at 120–60 fps) and causes a stutter there, so leave it off in timing runs), `nvn.rstats` (render thread, `[nvn] replay_stats = N`) and the main-thread wait split (`[kernel] occupancy = N`).
- **Settings:** every key has a row in `runtime/docs/CONFIG.md` (player and tuning keys, by topic, with a Kind column) or `runtime/docs/CONFIG_DEV.md` (logging, profiling, measurement, test). The build warns about a key the code reads with no row. A new key needs a row in the right topic; a key players may change also goes in `docs/SETTINGS_GUIDE.md`.
- **Noise:** the laptop's run-to-run spread is about ±2% on mean fps and more on 1% lows. Use 4–5 runs a side, and treat overlapping ranges as no result.

## 7. Where things are
| Area | Files |
|---|---|
| Lifter (ARM64 → C++) | `recomp/nxrecomp/` (`lift/a64.py`, `lift/tier2`, `opt.py`, `funcs.py`, `jumptables.py`); helper headers `recomp/include/nxrecomp/` (`ctx.h`, `cxx*.h`, `neon.h`, `fpexact.h`); per-game `recomp/games/fefw/` (hot.txt, inline.txt, config.py) |
| Game build | `game-build/fefw/src/` (`fefw_main.cpp`, `fefw_hle.cpp`), `game-build/release/fefw_build.py`; `docs/BUILDING.md`, `docs/PGO.md` |
| Calls, HLE, SDK overrides | `runtime/src/core/dispatch.cpp` (flat function table, thunks), `abi_glue.cpp`; overrides via `hle_register` + `module_override_symbol` (example: `kernel/busy_mutex.cpp`) |
| Threads and scheduling | `runtime/src/kernel/sched.cpp`, `kernel/` |
| Memory | `runtime/src/mem/memory.cpp` (heap section, lazy commit), `mem/write_watch.cpp` (write tracking for pool copies) |
| NVN → Vulkan | `runtime/src/gfx/nvn/`: `nvn_replay.cpp` (draw path, 6.8k lines), `nvn_cmdq.cpp` (record worker), `nvn_gpu.cpp` (barriers, passes), `nvn_gpu_pool.cpp` (imports, mirrors), `nvn_gpu_texture.cpp` (textures, census), `nvn_pipeline.cpp`, `nvn_shaders.cpp`, `api_dlss_replay.cpp` |
| Shaders | Offline translation at Set up: `tools/shaders/` (Ryujinx's C# translator built from staged sources plus patches, `ampere/` front end and decoder, `harness/`, `oracle/`); per-shader edits `tools/shaders/lighting_edit.py`. Loading and SPIR-V patching at run time: `runtime/src/gfx/nvn/nvn_shaders.cpp`, `nvn_spirv_patch.cpp` |
| Files | `runtime/src/services/fs_romfs.cpp` |
| Perf tools | `tools/perf/` (`ab_run.ps1`, `perf_report.py`, `hitch_detail.py`, `shot_diff.py`, `prof_hitch.py`) |
