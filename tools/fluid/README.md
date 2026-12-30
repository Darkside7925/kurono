# tools/fluid: repeatable fluidity benchmark for Kurono

The harness boots the shared QEMU/KVM rig, plays a scripted desktop scene through the input
path, records per-frame work time in the kernel (no serial I/O in the frame path), and turns the
serial log into numbers: frames, fps, work-time percentiles, histogram, dropped frames/s and the
worst stalls.

The number to watch on QEMU is **`work_ms` = render + present per frame**
against the **4.17 ms** budget of a 240 Hz panel. QEMU's scanout is 60 Hz all
the way to the guest in the default run, so the guest's fps says little about
the laptop; the per-frame work time does.

```
tools/fluid/run_scene.sh TAG SCENE LOAD     # boot + drive + analyze one run
tools/fluid/analyze.py LOG... [--hz 240] [--json out.json] [--report out.txt]
```

Example:

```
KERNEL=/mnt/sda4/kw/opt/build/a1-bench/kurono_base.elf \
  tools/fluid/run_scene.sh a1b-none-drag drag none
# -> /mnt/sda4/kw/opt/results/a1-bench/logs/a1b-none-drag.log
#    /mnt/sda4/kw/opt/results/a1-bench/reports/a1b-none-drag.{txt,json}
```

Scenes: `drag` | `resize` | `anim` | `scroll` (= `scroll-term` + `scroll-files`)
| `idle` | `wl` (= `wl-drag` + `wl-resize`) | `wl-drag` | `wl-resize` |
`many-windows` | `term-flood` | `alt-tab` | `maximize` | `menu-hover` |
`client-video` | `full-redraw` | `tab-hold` | `all`.
Loads: `none` | `churn` | `compiler` | `firefox` | `all`.

## What the scenes do

| scene | what it drives | evidence in the log |
| --- | --- | --- |
| `drag` | two windows; a constant-speed triangle-wave titlebar drag for 5 s (real `Mouse::mx/my` + synthetic button through the wm drag path) | `dragging=1` |
| `resize` | a real bottom-right resize drag (constant speed, both axes) for 5 s | `window WxH -> WxH` |
| `anim` | 10 x open, minimize, unminimize, close; waits for the wm springs between steps | `reps=10` |
| `scroll-term` | a kernel terminal with ~100 lines of `help` scrollback, wheel notches injected as usb-hid reports every 60 ms | `wheels=84` |
| `scroll-files` | the files app opened at `/system/bin` in a quarter-screen window, same wheel injection | `wheels=84` |
| `idle` | nothing: the damage-gated desktop's own fallback cadence (cursor/clock ticks) | frames only |
| `wl-drag` | spawns `userprogs/wl_shm_test` in its oracle mode (mode 1 = a full-surface repaint every ~16 ms); a 5 s titlebar drag of its xdg_toplevel | `client=1 dragging=1` |
| `wl-resize` | same client, a real bottom-right resize drag; the client re-creates its shm buffer at every configure | `client=1 win WxH -> WxH` |
| `many-windows` | 10 overlapping native windows; drags the top one for 2.2 s, then one from the middle (raised by the press) for 2.2 s | `windows=10 drags=2` |
| `term-flood` | a kernel terminal's `help` output re-queued as fast as it drains while a native window is dragged over it | `cmds=N dragging=1` |
| `alt-tab` | 4 windows; opens the alt-tab switcher, steps 3 times (forward, then backward on the next cycle), finishes, repeats | `windows=4 cycles=N` |
| `maximize` | one window: maximize, restore, snap left/right half, top-left quarter, restore, bottom-right, restore, maximize, restore; each spring is waited on | `cycles=N ops=N` |
| `menu-hover` | dock magnification sweep, top-menu-bar sweep, click the logo, hover the Start menu rows, close it | `cycles=N` |
| `client-video` | the same 60 fps wayland client underneath a native window that is dragged over it | `client=1 dragging=1` |
| `full-redraw` | the alt-tab scene's four windows, the whole screen damaged every frame: the cost of any full repaint (theme/wallpaper/resolution change, a >60% damage frame) | `windows=4` |
| `tab-hold` | the same four windows, the alt-tab switcher opened once and held at rest: a still frame for before/after screenshots | `windows=4` |

Each scene writes bracketing markers and then a per-frame dump:

```
[fluid] scene=drag start t=13569 idx=0 hz=240 budget_us=4166 out=2560x1600
[fluid] scene=drag end t=18576 frames=649 ms=5007 fps=130 work_us p50=... \
        max=... over=649 gap_max_us=13 end_hz=90 budget_us=4166 dragging=1 win_x=... 
[fluid] hist scene=drag bucket_us=100 bins=64:1,65:2,...   (100 us buckets)
[fluid] worst scene=drag rank=1 t=... work_us=... render_us=... present_us=... gap_us=...
[ff] s=0 t=13569 total=5410 render=4420 present=990 gap=8300   (one per frame)
```

## Kernel side (hook points)

New file `src/ui/fluid_bench.cpp` + `.h`; everything is inert unless
`kurono.fluid` is on the boot cmdline. The hooks are three lines:

| file:line | hook |
| --- | --- |
| `src/ui/gfx_bench.cpp:3,265` | include + `FluidBench::Tick()` at the top of `GfxBench::Tick` (gui loop, before the damage gate) |
| `src/ui/gfx_bench.cpp:401` | `FluidBench::FrameDone(render_ns, present_ns, passes)` at the top of `GfxBench::FrameDone` (inside the present lock, after the frame) |
| `src/kernel/kurono_kernel.cpp:42,4342` | include + `FluidBench::Configure(boot_cmdline)` next to `GfxBench::Configure` |
| `src/Makefile:638` | the new object |

`src/proc/kernel_processes.cpp` is not touched. Per-frame records go to a static ring (8192 x
16 B) and are dumped from `Tick()` in batches of 120 lines after the scene ends, so the frame path
never touches the uart.

Boot flags: `kurono.fluid=all|1|on|<comma list>`, `<comma list>` may be any of
`drag,resize,anim,scroll,scroll-term,scroll-files,idle,wl,wl-drag,wl-resize,
many-windows,term-flood,alt-tab,maximize,menu-hover,client-video`;
`kurono.fluid.secs=N` (5), `kurono.fluid.reps=N` (10), `kurono.fluid.delay=MS`
(3000), `kurono.fluid.raw=0` (no `[ff]` dump). `all` now runs all 16 scenes.

`kurono.fcprof=1` adds one `[fcost]` line per second that splits each frame's
render into wallpaper / rest of the desktop / windows / taskbar / overlays,
separately for full-screen and partial frames (`kurono.fcprof=2` also prints
an `[fcwhy]` line for every frame that fell back to a full repaint and why).

The wayland scenes spawn the embedded `wl_shm_test` as a detached ring-3
process (oracle mode, driven through `/system/run/wlo_cmd` mode 1 = full
repaints at ~60 fps). They are skipped with `client=0` in the summary if the
boot has no AP threads and the client cannot start; everything else still
measures.

## Resolution: 2560x1600 works, but not through GRUB

GRUB on `-vga std` picks 1024x768 and `gfxpayload=keep` hands that to the
kernel. The kernel's own bochs/BGA driver does set arbitrary modes, so the
harness passes **`kurono.res=2560x1600`**; with run.sh's
`-global VGA.vgamem_mb=64` that is exact (16.4 MB framebuffer), confirmed by
`[DisplayMgr] Backend: BGA/VBE (QEMU stdvga) 2560x1600@32bpp`. `RES=none` keeps
the 1024x768 firmware mode for A/B. `-device VGA,xres=...` cannot be used
through run.sh (it would be a second VGA device next to `-vga std`).

## Pacing and what the numbers mean

* `kurono.panelhz=240 kurono.hz=240` (default `HZ=240`) asks for 240 and makes the frame pacer's
  ladder visible: on this host it steps 240, 165, 144, 120, 90 within a second, i.e. the guest
  cannot hold 240 at 2560x1600. `HZ=0` leaves the pacer on auto (60) for cadence-clean runs.
* `drop/s` counts frame intervals longer than the `--hz` period. While the pacer sits below the
  target it largely counts the pacer cadence, not a defect; the report says so in a note.
  `over`/`over_budget` counts frames whose work exceeded the budget. That is the fluidity number.
* `p99.9` equals `max` until a scene has ≥1000 frames (nearest-rank); `anim` (10 reps) is the scene
  with enough frames.
* The host also runs other QEMU guests, so stalls above ~100 ms are often host deschedules. The
  pairs below were run back to back.
* `churn` also floods the serial log (~7000 `Created process` lines, ~1 MB per run). In QEMU that is
  a file write; on the laptop it is a real 115200 uart, so churn's cost there will be larger than
  what is measured here.

### Boot-time noise: scenes start at `delay=22000 ms`

Boot services dump long serial blocks late: the hardware inventory runs at ~19.3 s (500 lines,
~0.5 s of compositor stall) and the KSA/policy selftests land around 11 to 18 s. With a 3 s delay
those landed inside a scene and produced fake 500 to 600 ms stalls. The default waits 22 s (26 s
with churn), so scenes are clean; `gap_max` in the results below is 7 to 28 ms, not 600 ms.

## Results (SMP=4, MEM=4G, 2560x1600, kintsugi 91435944)

Baseline per scene, then the same scene with `churn` (`kurono.churn=1
kurono.churn.rounds=0`, fork/exec/mmap churn for the whole run). Work time in
ms, 240 Hz budget = 4.17 ms. Raw logs and full reports:
`/mnt/sda4/kw/opt/results/a1-bench/` (`SUMMARY.txt` has all of it).

| scene | load | frames | fps | mean | p50 | p90 | p99 | p99.9 | max | gap_max | drop/s |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| drag | none | 678 | 135.6 | 5.69 | 5.66 | 6.03 | 6.35 | 6.53 | 6.53 | 11 | 95.8 |
| drag | churn | 539 | 107.7 | 6.42 | 6.47 | 6.82 | 7.66 | 12.85 | 12.85 | 21 | 142.7 |
| resize | none | 852 | 170.2 | 3.76 | 3.71 | 4.04 | 4.65 | 4.86 | 4.86 | 7 | 12.8 |
| resize | churn | 695 | 138.9 | 4.75 | 4.73 | 5.10 | 5.52 | 9.04 | 9.04 | 20 | 79.3 |
| anim | none | 1845 | 165.4 | 3.56 | 3.57 | 3.94 | 5.60 | 6.85 | 6.92 | 15 | 29.9 |
| anim | churn | 1157 | 102.5 | 4.44 | 4.33 | 5.17 | 7.63 | 10.70 | 14.04 | 28 | 141.2 |
| scroll-term | none | 343 | 68.6 | 4.37 | 4.40 | 4.67 | 5.03 | 5.14 | 5.14 | 48 | 164.5 |
| scroll-term | churn | 334 | 66.8 | 4.47 | 4.44 | 4.78 | 5.29 | 5.56 | 5.56 | 58 | 165.8 |
| scroll-files | none | 168 | 33.6 | 4.92 | 4.90 | 5.20 | 5.72 | 5.88 | 5.88 | 56 | 203.1 |
| scroll-files | churn | 157 | 31.4 | 4.68 | 4.63 | 4.90 | 5.66 | 6.48 | 6.48 | 228 | 207.0 |
| idle | none | 19 | 3.8 | 3.38 | 3.37 | 3.54 | 3.63 | 3.63 | 3.63 | 265 | 219.5 |
| idle | churn | 19 | 3.8 | 3.35 | 3.34 | 3.56 | 3.65 | 3.65 | 3.65 | 268 | 219.0 |

Reading it:

* **Nothing is under 4.17 ms at 2560x1600**, even before load. Drag has the worst mean (5.4 to
  5.7 ms across runs) and crosses 6.3 ms at p99, so a steady drag cannot hold 240 Hz on this tree.
  Present alone is about 0.9 to 1.3 ms per frame (a 16 MB copy to the write-combining framebuffer
  through `fb_copy_nt`), and render is 4.5 to 6 ms.
* Window animations are the cheapest per frame (mean 3.6 ms) but have the widest tail (p99.9
  6.9 to 10.7 ms): the spring/capture path spikes.
* `idle` runs at about 4 fps by design: the damage-gated loop falls back every ~250 ms when
  nothing is damaged. Its work time is still 3.4 ms per frame, so even a wakeup-only frame takes
  most of a 240 Hz budget. Worth a look.
* The stock baseline kernel with only `kurono.gfxbench=1` parses too: cursor 121 fps / mean 6.63 ms,
  drag 120 fps / 6.01 ms, and the cursor phase caught a 422 ms stall (before the driver, at a 3 s
  delay; that is the boot inventory class above). See `reports/a1b-base-gfxbench-2560.txt`.

### Real-use scenes

The eight `wl-*`/`many-windows`/`term-flood`/`alt-tab`/`maximize`/`menu-hover`/`client-video`
scenes were added on top of this harness and measured on the integ3-default kernel, none + churn.
Table, per-scene evidence and the over-budget flags: `/mnt/sda4/kw/opt/results/b9-scenes/SCENES.md`.
Short version: `menu-hover` (0.3 to 0.4 ms), `wl-resize` (1.0 to 1.2), `client-video` (1.0) and
`wl-drag` (0.7 to 1.0) hold 240 Hz; `alt-tab` fails (6.6 to 12.9 ms mean), `maximize` has a p99
16 to 22 ms morph tail, and a mid-stack `many-windows` drag has p99 4.4 to 4.9 ms.

## a2-trace integration

`analyze.py` prefers, per scene: `[fr]` (a2 level 2, exact percentiles + full
step attribution: in/wm/dmg/bg/win/fx/text/cur/present/kls/desched/allocs/
dmgpx/lat) > `[ff]` (this driver) > `[fstall]` (attribution only) > `[frame]`
(per-second aggregates, approximate percentiles, marked as such) >
`[gfxbench]` (phase aggregates). `[ftrace]` 1 s windows inside the scene are
carried into the report/JSON. Pass `TRACE=2` to run with
`kurono.gfxtrace=2` once an a2 kernel is merged; nothing changes on this tree
(the flag is simply unknown).

## Limitations / notes

* The desktop at boot restores a persisted session (a Files window). It is left as it is, and
  scenes add their own windows on top.
* `scroll-files` opens the files app through `KuiKernel::OpenArg("files", …)`. On an image with
  `apps.ring3` set that is the ring-3 build, whose window appears asynchronously. The driver waits
  for it (up to 3 s) before measuring.
* The terminal is a fixed 80x25 grid (660x432 px), so `scroll-term` exercises a small repaint; it
  is not a full-screen scroll benchmark.
* `compiler` queues `busybox sh /system/bin/kurono-selftest` (the devkit selftest: gcc + make)
  through `kurono.gui.run`; `firefox` uses the `@firefox` autorun sentinel. Both need the
  corresponding image content and are not part of the recorded baseline numbers.
  `LOADFLAGS="…"` appends any other kernel flags to a run.
* `run_scene.sh` serialises itself on `/tmp/a1-bench-qemu.lock`; only it starts QEMU (through the
  shared `run.sh`), one at a time.
