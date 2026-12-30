// Included by vm_host.cpp. Only the host and the disk log worker print events.
namespace VmTrace {
namespace {
    uint32_t lines;
    volatile uint32_t session, count;
    volatile bool threaded;
    uint64_t start;
    int wanted;
    const char* rejected;
    volatile uint32_t stalled, failed;
    uint64_t stall_at;
    struct Line {
        char b[640];
        unsigned n = 0;
        Line(const char* what, bool detail = false) {
            add(detail ? "[vmcpu+] " : "[vmcpu] "); add(what);
        }
        Line& add(const char* t) {
            while (*t && n < sizeof(b) - 3) b[n++] = *t++;
            return *this;
        }
        Line& num(const char* label, uint64_t v, unsigned base = 10) {
            char buf[24]; unsigned i = sizeof(buf) - 1; buf[i] = 0;
            do { buf[--i] = "0123456789abcdef"[v % base]; v /= base; } while (v);
            return add(label).add(buf + i);
        }
        void send(bool priority = false) {
            uint32_t before = __atomic_load_n(&lines, __ATOMIC_RELAXED);
            do {
                if (before >= (priority ? 200u : 88u)) return;
            } while (!__atomic_compare_exchange_n(&lines, &before, before + 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
            b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
            SerialLogger::Log(b);
        }
    };

    uint64_t age(uint64_t now, uint64_t then) { return now > then ? now - then : 0; }
    void portsLine(bool urgent) {
        uint32_t top[8] = {}, hits[8] = {};
        for (unsigned i = 0; i < 65536; ++i) {
            uint32_t v = __atomic_load_n(&ports[i], __ATOMIC_RELAXED);
            if (v <= hits[7]) continue;
            int j = 7;
            while (j && hits[j-1] < v) { hits[j] = hits[j-1]; top[j] = top[j-1]; --j; }
            top[j] = i; hits[j] = v;
        }
        Line l("I/O exits", true);
        for (int i = 0; i < 8 && hits[i]; ++i) l.num(" 0x", top[i], 16).num("=", hits[i]);
        l.send(urgent);
    }

    void diskLine(bool urgent) {
        const auto d = DiskSnapshot();
        if (!d.queued) return;
        Line("disk", true).num(" queued=",d.queued).num(" replied=",d.replied).num(" nudges=",d.nudges)
            .num(" delayed=",d.delayed).num(" delayed_replied=",d.delayed_replied)
            .num(" delayed_errors=",d.delayed_errors).num(" max_wait_at_nudge_us=",d.max_wait_us).send(urgent);
    }

    void dump(const char* event, bool full) {
        unsigned n = count;
        if (n > HV_MAX_VCPU) return;
        const bool th = threaded;
        const uint64_t now = Timer::GetRealMs64();
        const uint64_t ns = VMExitHandler::GuestClockNs();
        uint32_t r,w,f,e; VBlk::Stats(&r,&w,&f,&e);
        const int owner = lock_cpu;
        const uint32_t kls = LinuxSyscall::KlsOwnerCpu();
        Line h(event, true);
        h.num(" ms=", age(now,start)).num(" host_gap_ms=", age(now,g_beat_ms)).num(" cpus=",n);
        if (owner < 0) h.add(" vm_lock=free"); else h.num(" vm_lock_cpu=",owner);
        if (kls == 0xffffffffu) h.add(" kls=free");
        else h.num(" kls_cpu=",kls).num(" kls_ms=", LinuxSyscall::KlsHoldMs(kls));
        h.num(" reads=",r).num(" writes=",w).num(" flush=",f).num(" errors=",e).num(" pending=",DiskPending())
         .num(" console_bytes=",g_out_head).num(" now_ns=",ns).send(full);
        portsLine(full);
        diskLine(full);
        for (unsigned k = 0; k < n; ++k) {
            const State s = Read(k, th);
            const Counts& c = cpu[k];
            Line l("cpu",true);
            l.num("=", k).num(" exits=", s.exits).num(" halts=",c.halts).num(" kicks=",s.kicks)
             .num(" wakes=",c.wakes).num(" wake_ge10ms=",c.late_wakes).num(" max_wake_us=",c.worst_wake_ns/1000)
             .num(" fires=",c.fires).num(" fire_ge1ms=",c.late_fires).num(" max_late_us=",c.worst_ns/1000);
            if (full) {
                l.num(" rip=0x",s.rip,16).num(" IF=",(s.flags>>9)&1).num(" exit=",s.reason)
                 .num(" started=",s.started).num(" hlt=",s.halted).num(" parked=",s.parking)
                 .num(" busy=",s.busy).num(" guest_cpu_plus1=",s.host).num(" pv=",s.pv)
                 .num(" pv_pending=",s.pv_pending).num(" wake_wait_ms=",s.wake_at ? age(ns,s.wake_at)/1000000 : 0);
                if (n == 1 && !VLapic::X2()) {
                    const PITChannel& pit = VirtualDevices::GetPIT().channels[0];
                    l.num(" pit=",pit.counter).num(" reload=",pit.reload_value).num(" mode=",pit.mode);
                } else {
                    l.num(" due_ns=",VLapic::DueNs(k)).num(" lvt=0x",VLapic::Read(k,0x320),16);
                    for (int base = 0x200; base; base -= 0x100) {
                        l.add(base == 0x200 ? " irr=" : " isr=");
                        for (int i = 7; i >= 0; --i) l.num(i == 7 ? "" : ".", VLapic::Read(k,base+i*16),16);
                    }
                }
                if (k == 0) {
                    const VirtualPIC& a = VirtualDevices::GetMasterPIC();
                    const VirtualPIC& b = VirtualDevices::GetSlavePIC();
                    l.num(" pic_irr=0x",a.irr|(b.irr<<8),16).num(" pic_isr=0x",a.isr|(b.isr<<8),16)
                     .num(" pic_mask=0x",a.imr|(b.imr<<8),16);
                }
            }
            l.send(full);
        }
    }
}

void Reject(const char* reason) { __atomic_store_n(&rejected, reason, __ATOMIC_RELEASE); }
void Begin(uint32_t mb) {
    count = 0; threaded = false; wanted = 0;
    for (auto& p : ports) p = 0;
    for (int k = 0; k < HV_MAX_VCPU; ++k) cpu[k] = {};
    start = Timer::GetRealMs64();
    Line("Starting ").add(VMHost::DistroName()).num(" with ",mb).add(" MiB").send();
    Line("host",true).num(" online=",SMP::OnlineCount()).num(" free_mb=",PMM::GetFreeMemory()>>20)
        .num(" queued_ms=",g_req_ms ? age(start,g_req_ms) : 0).num(" fixed=",g_fixed)
        .num(" explicit_smp=",g_smp_explicit).num(" ram_override=",g_ram_cmdline).send();
    __atomic_add_fetch(&session, 1u, __ATOMIC_RELEASE);
}
void Plan(int n) { wanted = n; }
void Stage(const char* what, uint64_t a, uint64_t b) {
    Line(what,true).num(" ms=",age(Timer::GetRealMs64(),start)).num(" kernel_bytes=",a).num(" initrd_bytes=",b).send();
}
void Running() {
    threaded = Hypervisor::Threads();
    count = Hypervisor::GuestCpus();
    const char* why = g_fixed ? "fixed mode" : g_smp_explicit ? "boot option" :
                      g_distro == VMHost::DISTRO_KURONO ? "guest request" :
                      UIConfig::Int("linux.cpus",0) > 0 ? "settings limit" :
                      Hypervisor::ThreadsWanted() ? "available program CPUs" : "legacy mode";
    Line("Guest running after ").num("",age(Timer::GetRealMs64(),start)).num(" ms, requested ",wanted)
        .num(" CPUs, got ",count).add(" (").add(why).add(count < (unsigned)wanted ? ", limited by host)" : ")").send();
    Line("running",true).num(" threaded=",threaded).num(" x2apic=",VLapic::X2())
        .num(" disk_mb=",VBlk::Sectors()>>11).num(" lazy=",GuestMemoryManager::IsLazy()).send();
}
void End(const char* reason, bool failure) {
    if (!(__atomic_load_n(&session,__ATOMIC_ACQUIRE) & 1)) return;
    __atomic_add_fetch(&session,1u,__ATOMIC_RELEASE);
    Line("Guest ended after ").num("",age(Timer::GetRealMs64(),start)).add(" ms, ").add(reason).send(failure);
    const bool detail = (failure && !__atomic_exchange_n(&failed,1u,__ATOMIC_RELAXED)) || stalled == 1;
    if (stalled == 1) stalled = 2;
    dump("end",detail);
}

// Runs on the independent log worker. No VMCS, guest memory, VM lock or KLS access.
void Tick() {
    if (const char* r = __atomic_exchange_n(&rejected,(const char*)nullptr,__ATOMIC_ACQUIRE))
        Line("Start refused, ").add(r).send();
    const uint32_t id = __atomic_load_n(&session,__ATOMIC_ACQUIRE);
    if (!(id & 1)) return;
    struct Watch {
        uint32_t id, io, command;
        uint64_t last_io, last_console, console, summary, ready;
        bool sampled;
        struct { uint64_t exits, rip, last, same; } v[HV_MAX_VCPU];
    };
    static Watch w;
    const uint64_t now = Timer::GetRealMs64();
    if (w.id != id) { w = {}; w.id = id; w.last_io = w.last_console = w.summary = now; }
    if (g_agent_ready && !w.ready) {
        w.ready = now;
        Line("Guest agent ready after ").num("",age(now,start)).add(" ms").send();
    }
    const unsigned n = count;
    if (n > HV_MAX_VCPU) return;
    uint32_t r,wr,f,e; VBlk::Stats(&r,&wr,&f,&e);
    if (w.io != r+wr+f+e) { w.io = r+wr+f+e; w.last_io = now; }
    if (w.console != g_out_head) { w.console = g_out_head; w.last_console = now; }
    const char* cause = nullptr;
    int suspect = -1;
    const uint64_t ns = VMExitHandler::GuestClockNs();
    uint64_t halts=0, kicks=0, late=0, fires=0, late_timers=0, worst=0;
    for (unsigned i = 0; i < n; ++i) {
        const State s = Read(i,threaded);
        const Counts& c = cpu[i];
        halts+=c.halts; kicks+=s.kicks; late+=c.late_wakes; fires+=c.fires; late_timers+=c.late_fires;
        if (c.worst_wake_ns > worst) worst = c.worst_wake_ns;
        auto& v = w.v[i];
        const uint64_t due = n > 1 || VLapic::X2() ? VLapic::DueNs(i) : 0;
        const bool ready = s.pv_pending || (s.wake_at && (s.flags & 512)) ||
                           ((s.flags & 512) && ((due && due <= ns) || VLapic::Pending(i) >= 0));
        if (!v.last || s.exits != v.exits || (s.halted && !ready)) v.last = now;
        if (!v.same || !s.rip || s.rip != v.rip || s.halted) v.same = now;
        v.rip = s.rip; v.exits = s.exits;
        if (age(now,v.last) >= 10000) {
            cause = !s.started ? "CPU did not start" : s.halted ? "wake pending" : "no guest exits";
            suspect = (int)i;
        } else if (!cause && age(now,v.same) >= 10000 && age(now,w.last_io) >= 10000) {
            cause = "same active instruction"; suspect = (int)i;
        }
    }
    if (w.command != g_exec_id) { w.command = g_exec_id; w.last_console = now; }
    if (age(now,w.last_io) >= 10000) {
        if (DiskPending()) cause = "disk requests pending";
        else if (n && !w.ready && age(now,w.last_console) >= 10000) cause = "boot without console or disk progress";
        else if (g_exec_busy && !g_exec_done && age(now,w.last_console) >= 10000 && !cause) cause = "quiet guest command";
    }
    if (age(now,g_beat_ms) >= 10000) cause = "host thread not responding";
    if (id != __atomic_load_n(&session,__ATOMIC_ACQUIRE)) return;
    if (cause && !stalled) {
        stalled = 1; stall_at = now;
        Line l("Possible stall for 10 s, "); l.add(cause);
        if (suspect >= 0) l.num(" cpu=",suspect);
        l.send(true);
        dump("stall",true);
    } else if (!cause && stalled == 1) {
        stalled = 2;
        Line("Progress resumed ").num("",age(now,stall_at)).add(" ms after warning").send(true);
        dump("resumed",true);
    }
    if (!w.sampled && w.ready && age(now,w.ready) >= 5000) { w.sampled = true; dump("ready",false); }
    if (age(now,w.summary) >= 300000) {
        w.summary = now;
        diskLine(false);
        Line("totals",true).num(" ms=",age(now,start)).num(" halts=",halts).num(" kicks=",kicks)
            .num(" late_wakes=",late).num(" max_wake_us=",worst/1000).num(" fires=",fires)
            .num(" late_fires=",late_timers).num(" disk_ops=",w.io).send();
    }
}
}