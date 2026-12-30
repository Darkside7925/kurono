#pragma once
//  kurono os - kernel process registry
//
//  Owns the entry functions and spawn helper for the seven canonical
//  kernel processes: Network, Input, Audio, GUI, Shell, Logging,
//  Scheduler.  Called from kernel_main once all subsystems are
//  initialised.

#include "../kernel/types.h"

namespace KernelProcesses {
    // Spawn the seven kernel processes.  Returns the count actually
    // created (should always be 7 unless the PMM is exhausted).
    int  SpawnAll();

    // Optional hook the GUI process uses to honour the `kurono.gui.run`
    // autorun.  Called once early in the GUI loop.
    void SetGuiAutorun(const char* cmd);
    const char* GuiAutorun();

    // how long the gui process waits after coming up before it fires the
    // autorun. the default grace is pure dead time on the launch-to-paint
    // clock, so kurono.fastrun=1 shrinks it for the startup-latency work.
    // must be called before SpawnAll().
    void SetAutorunDelayMs(uint32_t ms);
    // sched=2: run terminal commands on worker kernel procs, concurrently per
    // window (default on); kurono.schedterm=0 keeps the single shell proc.
    void SetTermWorkers(bool on);
    void SetCpuLoadSecs(uint32_t secs);   // kurono.cpuload=N, [cpuload] cadence
    void SetSerTest(int mode);             // kurono.sertest=, see serial.h
    void SetInputKlsWhole(bool on);       // kurono.inputkls=1: the device polls run under kls again
    void SetHotplugThread(bool on);      // kurono.usb.hotplugthread=0
    void SetKlsHoldTest(int lo_ms, int hi_ms);   // kurono.kls.holdtest=LO-HI, a test: hold the big lock now and then
    void SetToneTest(int mode, int ahead_ms);    // kurono.tonetest=1|2, a test: a steady sine through the mixer
    void SetAudioKlsPump(bool on);
    void SetPaceLateTest(uint32_t ms);   // kurono.audiotest.pacelate        // kurono.audiokls=1: the mixer pump waits for kls again
    void SetTermTest(bool on);   // kurono.termtest=1 rig
    void SetKstackTest(bool on);   // kurono.kstacktest=1 rig
    // kurono.appexit=SECS: test rig only. after SECS from the gui coming up,
    // end any running firefox process group (as if the user closed it), then
    // print a [memboot] census 5 s later, to prove app memory is returned.
    void SetAppExitTest(uint32_t secs);

    // kurono.fpsbench=1: make the gui loop composite every iteration with no
    // frame pacing, so the [fps] serial line measures the render+present
    // pipeline rather than the damage gate. must be set before SpawnAll().
    void SetFpsBench(int mode);
    void SetPaceSleep(bool on);   // kurono.pacesleep=1
    void SetInputTryLock(bool on);   // kurono.input.trylock=0 reverts
    // long work of a background kernel proc (package and guest downloads) gives
    // the gui's cpu back while it waits and every 256 KB it hashes or unpacks.
    // kurono.svc.yield=0: busy waits, as before.
    void SetSvcYield(bool on);
    bool SvcYield();
    void SvcResched();             // Scheduler::CondResched under the flag
    // a pointer or key event arrived: wake the gui and the input process now
    // instead of at the end of their 16 / 8 ms sleeps. any cpu, irq safe.
    // kurono.input.wake=0: they sleep on.
    void InputPoke();
    void SetInputWake(bool on);
    void FramePoke();                    // an app handed in a frame: the gui loop looks at once
    void SetFrameTiming(bool poke, bool early, bool grid);   // kurono.wl.commitpoke / .earlycb, kurono.pace.keepgrid
    void SvcNap(uint32_t ms);      // sleep (flag on) or spin ms (flag off)
    // kurono.input.latepoll=1: poll the devices and take the pointer/key sample
    // right after the pacer's deadline wait, as late as possible before the
    // render, instead of before the damage gate. cuts up to a period of
    // event-to-photon latency.
    void SetInputLatePoll(bool on);
    // kurono.pace.spin=1: spin the last ~200 us before the frame deadline on
    // the tsc instead of yielding, so the frame starts on time.
    void SetPaceSpin(bool on);
    // kurono.gui.lazytm=1: skip the 5 s task-manager process walk in the frame
    // path while its window is closed.
    void SetGuiLazyTaskMgr(bool on);
    // kurono.pacetest=SECS: test rig only. for SECS seconds the gui loop feeds
    // the pacer a synthetic slow frame (15 ms, late) so the step-down ladder
    // and the idle recovery can be observed on qemu, which has no panel above
    // 60 hz. no hardware is touched and it never runs without the flag.
    void SetPaceTest(uint32_t secs);

    // arm a one-shot interactive ksa prompt demo (kurono.ksa.prompt boot gate).
    // once the desktop has presented a few frames the GUI process calls
    // KSA::PromptDemo() once, so a headless screendump can capture the real
    // on-screen modal and synthetic input can drive the verdict. want_cred
    // selects the credential-collecting variant (auth=kvault-only).
    void ArmKsaPromptDemo(bool want_cred);

    // arm a one-shot kj-scripted animation demo (kurono.kjdemo boot gate). once
    // the desktop is up the GUI process runs the shipped accent-animation .kj
    // script once, so a real on-screen animation is driven through the kj host
    // bindings (kss.transition/kss.set/ui.notify).
    void ArmKjDemo();

    // deterministic wallpaper damage test (kurono.wptest=1): open two plain
    // pattern windows and move/minimize/unminimize/close them on a fixed
    // schedule, logging [wptest] step=N so a headless harness can capture
    // pixel-identical screenshots with wallpaper damage-only on and off.
    void SetWpTest(int mode);

    // queue a shell command to run on the Shell kernel-process WITHOUT a
    // terminal window (desktop launchers, e.g. the firefox icon). output goes
    // to serial only. single slot: returns false if a previous detached
    // command is still queued or running.
    bool RunShellCommandDetached(const char* cmd);
    // the terminal exec bridge: run a kernel built-in for a program on a terminal's pty. the
    // output text and the program's stdio go to `pair`; returns the launcher slot (>= 0) or -1.
    // BridgeBusy: still running; BridgeCancel: kill its program group (ctrl+c).
    int  RunShellCommandBridge(const char* cmd, int pair);
    bool BridgeBusy(int pair);      // a bridged command of this terminal pair is still running
    void BridgeCancel(int pair);
    bool BridgeCancelRequested();

    // last Timer::GetRealMs() the gui process stamped at its loop top - the
    // graphics-loop heartbeat. PumpUI reads it to decide whether a live gui
    // process already owns input + rendering (fresh heartbeat -> PumpUI must
    // NOT run a second concurrent ui pipeline; that raced the wayland event
    // stream and the compositor from another cpu).
    uint32_t LastGuiFrameMs();
    void GuiIsHere();
}
