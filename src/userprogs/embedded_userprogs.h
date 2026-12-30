#pragma once
#include "../system/kasset.h"   // big payloads load on demand
// embedded user mode test programs, linked into the kernel image.
// objcopy turns src/userprogs/<name>.asm into an elf64 object, and that into a binary
// blob.

#include "../kernel/types.h"

extern "C" {
    extern const uint8_t _binary_hello_elf_bin_start[] __attribute__((weak));
    extern const uint8_t _binary_hello_elf_bin_end[]   __attribute__((weak));
    extern const uint8_t _binary_hello_x64_elf_bin_start[] __attribute__((weak));
    extern const uint8_t _binary_hello_x64_elf_bin_end[]   __attribute__((weak));
    extern const uint8_t _binary_kpython_elf_bin_start[]   __attribute__((weak));
    extern const uint8_t _binary_kpython_elf_bin_end[]     __attribute__((weak));
    // musl-static hello blob
    extern const uint8_t _binary_hello_musl_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_hello_musl_elf_end[]      __attribute__((weak));
    // musl-static ffmpeg blob
    extern const uint8_t _binary_ffmpeg_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_ffmpeg_elf_end[]          __attribute__((weak));
    // raw-protocol wl_shm wayland test client blob
    extern const uint8_t _binary_wl_shm_test_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_wl_shm_test_elf_end[]     __attribute__((weak));
    // pthreads smoke-test blob
    extern const uint8_t _binary_pthread_test_elf_start[]  __attribute__((weak));
    extern const uint8_t _binary_pthread_test_elf_end[]    __attribute__((weak));
    // L2 mmap hole reuse test blob
    extern const uint8_t _binary_mmap_reuse_test_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_mmap_reuse_test_elf_end[]   __attribute__((weak));
    // signal-delivery self-test blob
    extern const uint8_t _binary_kld_e1000e_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_kld_e1000e_elf_end[]      __attribute__((weak));
    extern const uint8_t _binary_kld_apitest_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_kld_apitest_elf_end[]     __attribute__((weak));
    extern const uint8_t _binary_kld_iwlwifi_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_kld_iwlwifi_elf_end[]      __attribute__((weak));
    extern const uint8_t _binary_uatest_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_kentest_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_kentest_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_btkeytest_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_btkeytest_elf_end[]      __attribute__((weak));
    // /dev/kshell gate blob (kurono.kshtest=1)
    extern const uint8_t _binary_kshtest_elf_start[]       __attribute__((weak));
    // ksh-run: the linux-side /dev/kshell client (claude's bash bridge)
    extern const uint8_t _binary_kshrun_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_kshrun_elf_end[]          __attribute__((weak));
    // kxfer: the guest end of the vmshare channel (vm xprep pushes it into a linux guest)
    extern const uint8_t _binary_kxfer_elf_start[]         __attribute__((weak));
    extern const uint8_t _binary_kxfer_elf_end[]           __attribute__((weak));
    // a real bash (static) for claude's bash tool, optional blob
    extern const uint8_t _binary_bash_elf_start[]          __attribute__((weak));
    extern const uint8_t _binary_bash_elf_end[]            __attribute__((weak));
    // static musl git, optional blob
    extern const uint8_t _binary_git_elf_start[]           __attribute__((weak));
    extern const uint8_t _binary_git_elf_end[]             __attribute__((weak));
    extern const uint8_t _binary_githttp_elf_start[]       __attribute__((weak));   // git-remote-http
    extern const uint8_t _binary_githttp_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_curl_elf_start[]          __attribute__((weak));   // real curl
    extern const uint8_t _binary_curl_elf_end[]            __attribute__((weak));
    // prebuilt static busybox - third-party linux binary smoke test
    extern const uint8_t _binary_busybox_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_busybox_elf_end[]         __attribute__((weak));
    // ai recovery client + optional baked api key (kurono.dsai=1)
    extern const uint8_t _binary_dsai_elf_start[]          __attribute__((weak));
    extern const uint8_t _binary_dsai_elf_end[]            __attribute__((weak));
    extern const uint8_t _binary_dsai_key_bin_start[]      __attribute__((weak));
    extern const uint8_t _binary_dsai_key_bin_end[]        __attribute__((weak));
    // https downloader for kpkg (kpkg install claude)
    extern const uint8_t _binary_kfetch_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_kfetch_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_kapk_elf_start[]          __attribute__((weak));
    extern const uint8_t _binary_kapk_elf_end[]            __attribute__((weak));
    // recovery toolbox: a ustar of musl-static rescue tools
    extern const uint8_t _binary_recovery_tools_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_recovery_tools_tar_end[]   __attribute__((weak));
    extern const uint8_t _binary_kshtest_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_uatest_elf_end[]          __attribute__((weak));
    // ring-3 audio daemon (kurono.r3audio=1)
    extern const uint8_t _binary_audiod_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_audiod_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_kvcpud_elf_start[]        __attribute__((weak));   // guest cpu threads
    extern const uint8_t _binary_kvcpud_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_kwallpaperd_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_kwallpaperd_elf_end[]     __attribute__((weak));
    // /system/bin/kaudio: audio restart/stop/status through /dev/kaudio
    extern const uint8_t _binary_kaudio_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_kaudio_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_irqlat_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_pollrestart_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_pollrestart_elf_end[]     __attribute__((weak));
    // per-syscall cost probe (kurono.sysbench=N)
    extern const uint8_t _binary_sysbench_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_sysbench_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_irqlat_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_smpscale_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_smpscale_elf_end[]        __attribute__((weak));
    // posix_spawn static-elf64 repro blob
    extern const uint8_t _binary_spawntest_elf_start[]     __attribute__((weak));
    extern const uint8_t _binary_spawntest_elf_end[]       __attribute__((weak));
    extern const uint8_t _binary_xdgopen_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_xdgopen_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_opentest_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_opentest_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_proctest_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_proctest_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_shmtest_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_shmtest_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_freezebusy_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_freezebusy_elf_end[]      __attribute__((weak));
    extern const uint8_t _binary_ipctest_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_ipctest_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_limtest_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_limtest_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_pulsefuzz_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_pulsefuzz_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_wlfuzz_elf_start[]         __attribute__((weak));
    extern const uint8_t _binary_wlfuzz_elf_end[]           __attribute__((weak));
    extern const uint8_t _binary_dbusfuzz_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_dbusfuzz_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_dvtest_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_dvtest_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_lotest_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_lotest_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_nltest_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_nltest_elf_end[]          __attribute__((weak));
    extern const uint8_t _binary_mictest_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_mictest_elf_end[]         __attribute__((weak));
    extern const uint8_t _binary_fpustress_elf_start[]     __attribute__((weak));
    extern const uint8_t _binary_fpustress_elf_end[]       __attribute__((weak));
    extern const uint8_t _binary_statxtest_elf_start[]     __attribute__((weak));
    extern const uint8_t _binary_statxtest_elf_end[]       __attribute__((weak));
    extern const uint8_t _binary_kldnetbench_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_kldnetbench_elf_end[]     __attribute__((weak));
    extern const uint8_t _binary_kld_acpi_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_kld_acpi_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_kld_i2chid_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_kld_i2chid_elf_end[]      __attribute__((weak));
    extern const uint8_t _binary_signal_test_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_signal_test_elf_end[]     __attribute__((weak));
    // interruptible-sleep self-test blob
    extern const uint8_t _binary_sleeptest_elf_start[]     __attribute__((weak));
    extern const uint8_t _binary_sleeptest_elf_end[]       __attribute__((weak));
    // close-on-exec + unix socket self-test blob
    extern const uint8_t _binary_fdtest_elf_start[]        __attribute__((weak));
    extern const uint8_t _binary_fdtest_elf_end[]          __attribute__((weak));
    // parallel tree-walk test blob (kurono.findtest=1)
    extern const uint8_t _binary_findtest_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_findtest_elf_end[]        __attribute__((weak));
    // dynamic musl pie blob - first ld-kurono dynamic-load test
    extern const uint8_t _binary_dyntest_elf_start[]       __attribute__((weak));
    extern const uint8_t _binary_dyntest_elf_end[]         __attribute__((weak));
    // musl libc.so blob - satisfies the pie's DT_NEEDED
    extern const uint8_t _binary_musl_libc_so_start[]      __attribute__((weak));
    extern const uint8_t _binary_musl_libc_so_end[]        __attribute__((weak));
    // libfoo.so blob - the dyntest pie's extra dependency
    extern const uint8_t _binary_libfoo_so_start[]         __attribute__((weak));
    extern const uint8_t _binary_libfoo_so_end[]           __attribute__((weak));
}

namespace EmbeddedUserprogs {

inline bool HasHello() {
    return _binary_hello_elf_bin_start != nullptr &&
           _binary_hello_elf_bin_end   != nullptr &&
           +_binary_hello_elf_bin_end > +_binary_hello_elf_bin_start;
}

inline const uint8_t* HelloData() {
    return _binary_hello_elf_bin_start;
}

inline uint32_t HelloSize() {
    return (uint32_t)((uintptr_t)_binary_hello_elf_bin_end -
                      (uintptr_t)_binary_hello_elf_bin_start);
}

inline bool HasHelloX64() {
    return _binary_hello_x64_elf_bin_start != nullptr &&
           _binary_hello_x64_elf_bin_end   != nullptr &&
           +_binary_hello_x64_elf_bin_end > +_binary_hello_x64_elf_bin_start;
}

inline const uint8_t* HelloX64Data() {
    return _binary_hello_x64_elf_bin_start;
}

inline uint32_t HelloX64Size() {
    return (uint32_t)((uintptr_t)_binary_hello_x64_elf_bin_end -
                      (uintptr_t)_binary_hello_x64_elf_bin_start);
}

inline bool HasKpython() {
    return KAsset::Has("KPYTHON ELF", _binary_kpython_elf_bin_start, _binary_kpython_elf_bin_end);   // linked in, or read from the KURONO partition on demand
}
inline const uint8_t* KpythonData() { return KAsset::Data("KPYTHON ELF", _binary_kpython_elf_bin_start, _binary_kpython_elf_bin_end); }   // on-demand asset
inline uint32_t KpythonSize() {
    return KAsset::Size("KPYTHON ELF", _binary_kpython_elf_bin_start, _binary_kpython_elf_bin_end);
}

// musl-static hello accessors
inline bool HasMuslHello() {
    return _binary_hello_musl_elf_start != nullptr &&
           _binary_hello_musl_elf_end   != nullptr &&
           +_binary_hello_musl_elf_end > +_binary_hello_musl_elf_start;
}
inline const uint8_t* MuslHelloData() { return _binary_hello_musl_elf_start; }
inline uint32_t MuslHelloSize() {
    return (uint32_t)((uintptr_t)_binary_hello_musl_elf_end -
                      (uintptr_t)_binary_hello_musl_elf_start);
}

// musl-static ffmpeg accessors
inline bool FfmpegLinked() { return KAsset::Linked(_binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end); }
inline bool KldE1000eLinked() { return KAsset::Linked(_binary_kld_e1000e_elf_start, _binary_kld_e1000e_elf_end); }
inline bool KpythonLinked() { return KAsset::Linked(_binary_kpython_elf_bin_start, _binary_kpython_elf_bin_end); }
inline bool HasFfmpeg() {
    return KAsset::Has("FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);   // linked in, or read from the KURONO partition on demand
}
inline const uint8_t* FfmpegData() { return KAsset::Data("FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end); }   // on-demand asset
inline uint32_t FfmpegSize() {
    return KAsset::Size("FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);
}

// raw-protocol wl_shm wayland test client accessors
inline bool HasWlShmTest() {
    return _binary_wl_shm_test_elf_start != nullptr &&
           _binary_wl_shm_test_elf_end   != nullptr &&
           +_binary_wl_shm_test_elf_end > +_binary_wl_shm_test_elf_start;
}
inline const uint8_t* WlShmTestData() { return _binary_wl_shm_test_elf_start; }
inline uint32_t WlShmTestSize() {
    return (uint32_t)((uintptr_t)_binary_wl_shm_test_elf_end -
                      (uintptr_t)_binary_wl_shm_test_elf_start);
}

// L2 mmap hole reuse test accessors
inline bool HasMmapReuseTest() {
    return _binary_mmap_reuse_test_elf_start != nullptr &&
           _binary_mmap_reuse_test_elf_end   != nullptr &&
           +_binary_mmap_reuse_test_elf_end > +_binary_mmap_reuse_test_elf_start;
}
inline const uint8_t* MmapReuseTestData() { return _binary_mmap_reuse_test_elf_start; }
inline uint32_t MmapReuseTestSize() {
    return (uint32_t)((uintptr_t)_binary_mmap_reuse_test_elf_end -
                      (uintptr_t)_binary_mmap_reuse_test_elf_start);
}

// pthreads smoke-test accessors
inline bool HasPthreadTest() {
    return _binary_pthread_test_elf_start != nullptr &&
           _binary_pthread_test_elf_end   != nullptr &&
           +_binary_pthread_test_elf_end > +_binary_pthread_test_elf_start;
}
inline const uint8_t* PthreadTestData() { return _binary_pthread_test_elf_start; }
inline uint32_t PthreadTestSize() {
    return (uint32_t)((uintptr_t)_binary_pthread_test_elf_end -
                      (uintptr_t)_binary_pthread_test_elf_start);
}

// signal-delivery self-test accessors
inline bool HasSignalTest() {
    return _binary_signal_test_elf_start != nullptr &&
           _binary_signal_test_elf_end   != nullptr &&
           +_binary_signal_test_elf_end > +_binary_signal_test_elf_start;
}
inline const uint8_t* SignalTestData() { return _binary_signal_test_elf_start; }
inline uint32_t SignalTestSize() {
    return (uint32_t)((uintptr_t)_binary_signal_test_elf_end -
                      (uintptr_t)_binary_signal_test_elf_start);
}

// interruptible-sleep self-test accessors
inline bool HasSleepTest() {
    return _binary_sleeptest_elf_start != nullptr &&
           _binary_sleeptest_elf_end   != nullptr &&
           +_binary_sleeptest_elf_end > +_binary_sleeptest_elf_start;
}
inline const uint8_t* SleepTestData() { return _binary_sleeptest_elf_start; }
inline uint32_t SleepTestSize() {
    return (uint32_t)((uintptr_t)_binary_sleeptest_elf_end -
                      (uintptr_t)_binary_sleeptest_elf_start);
}

// fdtest accessors
inline bool HasFdTest() {
    return _binary_fdtest_elf_start != nullptr &&
           _binary_fdtest_elf_end   != nullptr &&
           +_binary_fdtest_elf_end > +_binary_fdtest_elf_start;
}
inline const uint8_t* FdTestData() { return _binary_fdtest_elf_start; }
inline uint32_t FdTestSize() {
    return (uint32_t)((uintptr_t)_binary_fdtest_elf_end -
                      (uintptr_t)_binary_fdtest_elf_start);
}

// kld acpica container accessors (kurono.kld.acpi=1)
// linked, or KLDACPI.ELF in the KURONO root (KURONO_PACK_KLDACPI, the default)
inline bool HasKldAcpi() {
    return KAsset::Has("KLDACPI ELF", _binary_kld_acpi_elf_start, _binary_kld_acpi_elf_end);
}
inline const uint8_t* KldAcpiData() { return _binary_kld_acpi_elf_start; }
inline uint32_t KldAcpiSize() {
    return (uint32_t)((uintptr_t)_binary_kld_acpi_elf_end - (uintptr_t)_binary_kld_acpi_elf_start);
}

// kld real touchpad family accessors (kurono.kld=i2chid)
inline bool HasKldI2chid() {
    return _binary_kld_i2chid_elf_start != nullptr && _binary_kld_i2chid_elf_end != nullptr &&
           +_binary_kld_i2chid_elf_end > +_binary_kld_i2chid_elf_start;
}
inline const uint8_t* KldI2chidData() { return _binary_kld_i2chid_elf_start; }
inline uint32_t KldI2chidSize() {
    return (uint32_t)((uintptr_t)_binary_kld_i2chid_elf_end - (uintptr_t)_binary_kld_i2chid_elf_start);
}

// kld network a/b instrument accessors (kurono.kld.bench=1)
inline bool HasKldBench() {
    return _binary_kldnetbench_elf_start != nullptr && _binary_kldnetbench_elf_end != nullptr &&
           +_binary_kldnetbench_elf_end > +_binary_kldnetbench_elf_start;
}
inline const uint8_t* KldBenchData() { return _binary_kldnetbench_elf_start; }
inline uint32_t KldBenchSize() {
    return (uint32_t)((uintptr_t)_binary_kldnetbench_elf_end - (uintptr_t)_binary_kldnetbench_elf_start);
}

// userspace wake-latency probe accessors (kurono.irqlat)
inline bool HasIrqLat() {
    return _binary_irqlat_elf_start != nullptr &&
           _binary_irqlat_elf_end   != nullptr &&
           +_binary_irqlat_elf_end > +_binary_irqlat_elf_start;
}
inline const uint8_t* IrqLatData() { return _binary_irqlat_elf_start; }
inline uint32_t IrqLatSize() {
    return (uint32_t)((uintptr_t)_binary_irqlat_elf_end -
                      (uintptr_t)_binary_irqlat_elf_start);
}

// parked-poll cost probe accessors (kurono.pollrestart=N[,kind])
inline bool HasPollRestart() {
    return _binary_pollrestart_elf_start != nullptr &&
           _binary_pollrestart_elf_end   != nullptr &&
           +_binary_pollrestart_elf_end > +_binary_pollrestart_elf_start;
}
inline const uint8_t* PollRestartData() { return _binary_pollrestart_elf_start; }
inline uint32_t PollRestartSize() {
    return (uint32_t)((uintptr_t)_binary_pollrestart_elf_end -
                      (uintptr_t)_binary_pollrestart_elf_start);
}

// per-syscall cost probe accessors (kurono.sysbench=N)
inline bool HasSysBench() {
    return _binary_sysbench_elf_start != nullptr &&
           _binary_sysbench_elf_end   != nullptr &&
           +_binary_sysbench_elf_end > +_binary_sysbench_elf_start;
}
inline const uint8_t* SysBenchData() { return _binary_sysbench_elf_start; }
inline uint32_t SysBenchSize() {
    return (uint32_t)((uintptr_t)_binary_sysbench_elf_end -
                      (uintptr_t)_binary_sysbench_elf_start);
}

// cpu scaling probe accessors (kurono.smpscale)
inline bool HasSmpScale() {
    return _binary_smpscale_elf_start != nullptr &&
           _binary_smpscale_elf_end   != nullptr &&
           +_binary_smpscale_elf_end > +_binary_smpscale_elf_start;
}
inline const uint8_t* SmpScaleData() { return _binary_smpscale_elf_start; }
inline uint32_t SmpScaleSize() {
    return (uint32_t)((uintptr_t)_binary_smpscale_elf_end - (uintptr_t)_binary_smpscale_elf_start);
}

// posix_spawn static-elf64 repro accessors (kurono.spawntest=1)
inline bool HasSpawnTest() {
    return _binary_spawntest_elf_start != nullptr &&
           _binary_spawntest_elf_end   != nullptr &&
           +_binary_spawntest_elf_end > +_binary_spawntest_elf_start;
}
inline const uint8_t* SpawnTestData() { return _binary_spawntest_elf_start; }
inline uint32_t SpawnTestSize() {
    return (uint32_t)((uintptr_t)_binary_spawntest_elf_end -
                      (uintptr_t)_binary_spawntest_elf_start);
}

// ring-3 vector state stress (kurono.fpustress=1)
inline bool HasFpuStress() {
    return _binary_fpustress_elf_start != nullptr &&
           _binary_fpustress_elf_end   != nullptr &&
           +_binary_fpustress_elf_end > +_binary_fpustress_elf_start;
}
inline const uint8_t* FpuStressData() { return _binary_fpustress_elf_start; }
inline uint32_t FpuStressSize() {
    return (uint32_t)((uintptr_t)_binary_fpustress_elf_end - (uintptr_t)_binary_fpustress_elf_start);
}
// ipc and file checks (kurono.ipctest=1)
inline bool HasIpcTest() {
    return _binary_ipctest_elf_start != nullptr &&
           +_binary_ipctest_elf_end > +_binary_ipctest_elf_start;
}
inline const uint8_t* IpcTestData() { return _binary_ipctest_elf_start; }
inline uint32_t IpcTestSize() {
    return (uint32_t)((uintptr_t)_binary_ipctest_elf_end - (uintptr_t)_binary_ipctest_elf_start);
}
// open-file and path limit checks (kurono.limtest=1)
inline bool HasLimeTest() {
    return _binary_limtest_elf_start != nullptr &&
           _binary_limtest_elf_end   != nullptr &&
           +_binary_limtest_elf_end > +_binary_limtest_elf_start;
}
inline const uint8_t* LimeTestData() { return _binary_limtest_elf_start; }
inline uint32_t LimeTestSize() {
    return (uint32_t)((uintptr_t)_binary_limtest_elf_end - (uintptr_t)_binary_limtest_elf_start);
}

// pulse server protocol fuzzer (kurono.pulsefuzz=1)
inline bool HasPulseFuzz() {
    return _binary_pulsefuzz_elf_start != nullptr &&
           _binary_pulsefuzz_elf_end   != nullptr &&
           +_binary_pulsefuzz_elf_end > +_binary_pulsefuzz_elf_start;
}
inline const uint8_t* PulseFuzzData() { return _binary_pulsefuzz_elf_start; }
inline uint32_t PulseFuzzSize() {
    return (uint32_t)((uintptr_t)_binary_pulsefuzz_elf_end - (uintptr_t)_binary_pulsefuzz_elf_start);
}

// dbus session bus fuzzer (kurono.dbusfuzz=1)
inline bool HasDBusFuzz() {
    return _binary_dbusfuzz_elf_start != nullptr &&
           _binary_dbusfuzz_elf_end   != nullptr &&
           +_binary_dbusfuzz_elf_end > +_binary_dbusfuzz_elf_start;
}
inline const uint8_t* DBusFuzzData() { return _binary_dbusfuzz_elf_start; }
inline uint32_t DBusFuzzSize() {
    return (uint32_t)((uintptr_t)_binary_dbusfuzz_elf_end - (uintptr_t)_binary_dbusfuzz_elf_start);
}

// wayland protocol fuzzer (kurono.wlfuzz=1)
inline bool HasWlFuzz() {
    return _binary_wlfuzz_elf_start != nullptr &&
           _binary_wlfuzz_elf_end   != nullptr &&
           +_binary_wlfuzz_elf_end > +_binary_wlfuzz_elf_start;
}
inline const uint8_t* WlFuzzData() { return _binary_wlfuzz_elf_start; }
inline uint32_t WlFuzzSize() {
    return (uint32_t)((uintptr_t)_binary_wlfuzz_elf_end - (uintptr_t)_binary_wlfuzz_elf_start);
}

// data volume standard test (kurono.dvtest=1)
inline bool HasDvTest() {
    return _binary_dvtest_elf_start != nullptr &&
           _binary_dvtest_elf_end   != nullptr &&
           +_binary_dvtest_elf_end > +_binary_dvtest_elf_start;
}
inline const uint8_t* DvTestData() { return _binary_dvtest_elf_start; }
inline uint32_t DvTestSize() {
    return (uint32_t)((uintptr_t)_binary_dvtest_elf_end - (uintptr_t)_binary_dvtest_elf_start);
}

// ring-3 busy load for the freeze test (kurono.freezetest=6)
inline bool HasFreezeBusy() {
    return _binary_freezebusy_elf_start != nullptr &&
           _binary_freezebusy_elf_end   != nullptr &&
           +_binary_freezebusy_elf_end > +_binary_freezebusy_elf_start;
}
inline const uint8_t* FreezeBusyData() { return _binary_freezebusy_elf_start; }
inline uint32_t FreezeBusySize() {
    return (uint32_t)((uintptr_t)_binary_freezebusy_elf_end - (uintptr_t)_binary_freezebusy_elf_start);
}

// shared mappings + inotify checks (kurono.shmtest=1)
inline bool HasShmTest() {
    return _binary_shmtest_elf_start != nullptr &&
           +_binary_shmtest_elf_end > +_binary_shmtest_elf_start;
}
inline const uint8_t* ShmTestData() { return _binary_shmtest_elf_start; }
inline uint32_t ShmTestSize() {
    return (uint32_t)((uintptr_t)_binary_shmtest_elf_end - (uintptr_t)_binary_shmtest_elf_start);
}

// loopback and server checks (kurono.lotest=1)
inline bool HasLoTest() {
    return _binary_lotest_elf_start != nullptr &&
           _binary_lotest_elf_end   != nullptr &&
           +_binary_lotest_elf_end > +_binary_lotest_elf_start;
}
inline const uint8_t* LoTestData() { return _binary_lotest_elf_start; }
inline uint32_t LoTestSize() {
    return (uint32_t)((uintptr_t)_binary_lotest_elf_end - (uintptr_t)_binary_lotest_elf_start);
}
// hostile netlink and SIOCGIF checks (kurono.nltest=1)
inline bool HasNlTest() {
    return _binary_nltest_elf_start != nullptr &&
           _binary_nltest_elf_end   != nullptr &&
           +_binary_nltest_elf_end > +_binary_nltest_elf_start;
}
inline const uint8_t* NlTestData() { return _binary_nltest_elf_start; }
inline uint32_t NlTestSize() {
    return (uint32_t)((uintptr_t)_binary_nltest_elf_end - (uintptr_t)_binary_nltest_elf_start);
}
inline bool HasMicTest() {
    return _binary_mictest_elf_start != nullptr &&
           _binary_mictest_elf_end   != nullptr &&
           +_binary_mictest_elf_end > +_binary_mictest_elf_start;
}
inline const uint8_t* MicTestData() { return _binary_mictest_elf_start; }
inline uint32_t MicTestSize() {
    return (uint32_t)((uintptr_t)_binary_mictest_elf_end - (uintptr_t)_binary_mictest_elf_start);
}
// process / signal / limit syscall checks (kurono.proctest=1)
inline bool HasProcTest() {
    return _binary_proctest_elf_start != nullptr &&
           _binary_proctest_elf_end   != nullptr &&
           +_binary_proctest_elf_end > +_binary_proctest_elf_start;
}
inline const uint8_t* ProcTestData() { return _binary_proctest_elf_start; }
inline uint32_t ProcTestSize() {
    return (uint32_t)((uintptr_t)_binary_proctest_elf_end - (uintptr_t)_binary_proctest_elf_start);
}

// open-items checks (kurono.opentest=1)
inline bool HasOpenTest() {
    return _binary_opentest_elf_start != nullptr &&
           _binary_opentest_elf_end   != nullptr &&
           +_binary_opentest_elf_end > +_binary_opentest_elf_start;
}
inline const uint8_t* OpenTestData() { return _binary_opentest_elf_start; }
inline uint32_t OpenTestSize() {
    return (uint32_t)((uintptr_t)_binary_opentest_elf_end - (uintptr_t)_binary_opentest_elf_start);
}

// statx(2) checks (kurono.statxtest=1)
inline bool HasStatxTest() {
    return _binary_statxtest_elf_start != nullptr &&
           _binary_statxtest_elf_end   != nullptr &&
           +_binary_statxtest_elf_end > +_binary_statxtest_elf_start;
}
inline const uint8_t* StatxTestData() { return _binary_statxtest_elf_start; }
inline uint32_t StatxTestSize() {
    return (uint32_t)((uintptr_t)_binary_statxtest_elf_end - (uintptr_t)_binary_statxtest_elf_start);
}

// KLD driver-container accessors (kurono.kld=1)
inline bool HasKldE1000e() {
    return KAsset::Has("KLDE1K  ELF", _binary_kld_e1000e_elf_start, _binary_kld_e1000e_elf_end);   // linked in, or read from the KURONO partition on demand
}
inline const uint8_t* KldE1000eData() { return KAsset::Data("KLDE1K  ELF", _binary_kld_e1000e_elf_start, _binary_kld_e1000e_elf_end); }   // on-demand asset
inline uint32_t KldE1000eSize() {
    return KAsset::Size("KLDE1K  ELF", _binary_kld_e1000e_elf_start, _binary_kld_e1000e_elf_end);
}

// KLD shim self-test accessors (kurono.kld=apitest)
inline bool HasKldApitest() {
    return _binary_kld_apitest_elf_start != nullptr &&
           _binary_kld_apitest_elf_end   != nullptr &&
           +_binary_kld_apitest_elf_end > +_binary_kld_apitest_elf_start;
}
inline const uint8_t* KldApitestData() { return _binary_kld_apitest_elf_start; }
inline uint32_t KldApitestSize() {
    return (uint32_t)((uintptr_t)_binary_kld_apitest_elf_end -
                      (uintptr_t)_binary_kld_apitest_elf_start);
}

// iwlwifi hardware-container accessors (kurono.kld=iwlwifi)
inline bool HasKldIwlwifi() {
    return _binary_kld_iwlwifi_elf_start != nullptr &&
           _binary_kld_iwlwifi_elf_end   != nullptr &&
           +_binary_kld_iwlwifi_elf_end > +_binary_kld_iwlwifi_elf_start;
}
inline const uint8_t* KldIwlwifiData() { return _binary_kld_iwlwifi_elf_start; }
inline uint32_t KldIwlwifiSize() {
    return (uint32_t)((uintptr_t)_binary_kld_iwlwifi_elf_end -
                      (uintptr_t)_binary_kld_iwlwifi_elf_start);
}

// user-pointer validation test accessors (kurono.uatest=1)
inline bool HasKenTest() {
    return _binary_kentest_elf_start != nullptr &&
           _binary_kentest_elf_end   != nullptr &&
           +_binary_kentest_elf_end > +_binary_kentest_elf_start;
}
inline const uint8_t* KenTestData() { return _binary_kentest_elf_start; }
inline bool HasBtKeyTest() {
    return _binary_btkeytest_elf_start != nullptr &&
           _binary_btkeytest_elf_end   != nullptr &&
           +_binary_btkeytest_elf_end > +_binary_btkeytest_elf_start;
}
inline const uint8_t* BtKeyTestData() { return _binary_btkeytest_elf_start; }
inline uint32_t BtKeyTestSize() {
    return (uint32_t)((uintptr_t)_binary_btkeytest_elf_end -
                      (uintptr_t)_binary_btkeytest_elf_start);
}
inline uint32_t KenTestSize() {
    return (uint32_t)((uintptr_t)_binary_kentest_elf_end -
                      (uintptr_t)_binary_kentest_elf_start);
}

inline bool HasUaTest() {
    return _binary_uatest_elf_start != nullptr &&
           _binary_uatest_elf_end   != nullptr &&
           +_binary_uatest_elf_end > +_binary_uatest_elf_start;
}
inline const uint8_t* UaTestData() { return _binary_uatest_elf_start; }
inline uint32_t UaTestSize() {
    return (uint32_t)((uintptr_t)_binary_uatest_elf_end -
                      (uintptr_t)_binary_uatest_elf_start);
}


// ring-3 audio daemon (kurono.r3audio=1)
inline bool HasKvcpud() { return _binary_kvcpud_elf_start != nullptr && +_binary_kvcpud_elf_end > +_binary_kvcpud_elf_start; }
inline const uint8_t* KvcpudData() { return _binary_kvcpud_elf_start; }
inline uint32_t KvcpudSize() { return (uint32_t)((uintptr_t)_binary_kvcpud_elf_end - (uintptr_t)_binary_kvcpud_elf_start); }
inline bool HasKwallpaperd() {
    return _binary_kwallpaperd_elf_start != nullptr && _binary_kwallpaperd_elf_end != nullptr &&
           +_binary_kwallpaperd_elf_end > +_binary_kwallpaperd_elf_start;
}
inline const uint8_t* KwallpaperdData() { return _binary_kwallpaperd_elf_start; }
inline uint32_t KwallpaperdSize() {
    return (uint32_t)((uintptr_t)_binary_kwallpaperd_elf_end - (uintptr_t)_binary_kwallpaperd_elf_start);
}
inline bool HasAudiod() {
    return _binary_audiod_elf_start != nullptr &&
           _binary_audiod_elf_end   != nullptr &&
           +_binary_audiod_elf_end > +_binary_audiod_elf_start;
}
inline const uint8_t* AudiodData() { return _binary_audiod_elf_start; }
inline uint32_t AudiodSize() {
    return (uint32_t)((uintptr_t)_binary_audiod_elf_end -
                      (uintptr_t)_binary_audiod_elf_start);
}

// audio control tool accessors
inline bool HasKaudio() {
    return _binary_kaudio_elf_start != nullptr &&
           _binary_kaudio_elf_end   != nullptr &&
           +_binary_kaudio_elf_end > +_binary_kaudio_elf_start;
}
inline const uint8_t* KaudioData() { return _binary_kaudio_elf_start; }
inline uint32_t KaudioSize() {
    return (uint32_t)((uintptr_t)_binary_kaudio_elf_end -
                      (uintptr_t)_binary_kaudio_elf_start);
}

// /dev/kshell gate accessors (kurono.kshtest=1)
inline bool HasKshTest() {
    return _binary_kshtest_elf_start != nullptr &&
           _binary_kshtest_elf_end   != nullptr &&
           +_binary_kshtest_elf_end > +_binary_kshtest_elf_start;
}
inline const uint8_t* KshTestData() { return _binary_kshtest_elf_start; }
inline uint32_t KshTestSize() {
    return (uint32_t)((uintptr_t)_binary_kshtest_elf_end -
                      (uintptr_t)_binary_kshtest_elf_start);
}

// busybox accessors (kurono.bbtest=1)
inline bool HasBusybox() {
    return _binary_busybox_elf_start != nullptr &&
           _binary_busybox_elf_end   != nullptr &&
           +_binary_busybox_elf_end > +_binary_busybox_elf_start;
}
inline const uint8_t* BusyboxData() { return _binary_busybox_elf_start; }
inline uint32_t BusyboxSize() {
    return (uint32_t)((uintptr_t)_binary_busybox_elf_end -
                      (uintptr_t)_binary_busybox_elf_start);
}

// real bash accessors (optional blob).
inline bool HasBashStatic() {
    return KAsset::Has("BASH    ELF", _binary_bash_elf_start, _binary_bash_elf_end);
}
inline const uint8_t* BashStaticData() {
    return KAsset::Data("BASH    ELF", _binary_bash_elf_start, _binary_bash_elf_end);
}
inline uint32_t BashStaticSize() {
    return KAsset::Size("BASH    ELF", _binary_bash_elf_start, _binary_bash_elf_end);
}

// static git accessors (optional blob).
inline bool HasGitStatic() {
    return KAsset::Has("GIT     ELF", _binary_git_elf_start, _binary_git_elf_end);
}
inline const uint8_t* GitStaticData() {
    return KAsset::Data("GIT     ELF", _binary_git_elf_start, _binary_git_elf_end);
}
inline uint32_t GitStaticSize() {
    return KAsset::Size("GIT     ELF", _binary_git_elf_start, _binary_git_elf_end);
}

// git-remote-http and curl (optional blobs, static musl + openssl).
inline bool HasGitHttp() { return KAsset::Has("GITHTTP ELF", _binary_githttp_elf_start, _binary_githttp_elf_end); }
inline const uint8_t* GitHttpData() { return KAsset::Data("GITHTTP ELF", _binary_githttp_elf_start, _binary_githttp_elf_end); }
inline uint32_t GitHttpSize() { return KAsset::Size("GITHTTP ELF", _binary_githttp_elf_start, _binary_githttp_elf_end); }
inline bool HasCurl() { return KAsset::Has("CURL    ELF", _binary_curl_elf_start, _binary_curl_elf_end); }
inline const uint8_t* CurlData() { return KAsset::Data("CURL    ELF", _binary_curl_elf_start, _binary_curl_elf_end); }
inline uint32_t CurlSize() { return KAsset::Size("CURL    ELF", _binary_curl_elf_start, _binary_curl_elf_end); }

// ksh-run accessors, the bridge from the agent's bash to /dev/kshell.
inline bool HasKshrun() {
    return _binary_kshrun_elf_start != nullptr &&
           _binary_kshrun_elf_end   != nullptr &&
           +_binary_kshrun_elf_end > +_binary_kshrun_elf_start;
}
inline const uint8_t* KshrunData() { return _binary_kshrun_elf_start; }
inline uint32_t KshrunSize() {
    return (uint32_t)((uintptr_t)_binary_kshrun_elf_end -
                      (uintptr_t)_binary_kshrun_elf_start);
}

// kxfer accessors
inline bool HasKxfer() {
    return _binary_kxfer_elf_start != nullptr && _binary_kxfer_elf_end != nullptr &&
           +_binary_kxfer_elf_end > +_binary_kxfer_elf_start;
}
inline const uint8_t* KxferData() { return _binary_kxfer_elf_start; }
inline uint32_t KxferSize() { return (uint32_t)((uintptr_t)_binary_kxfer_elf_end - (uintptr_t)_binary_kxfer_elf_start); }

// ai recovery client accessors (kurono.dsai=1)
inline bool HasDsai() {
    return _binary_dsai_elf_start != nullptr &&
           _binary_dsai_elf_end   != nullptr &&
           +_binary_dsai_elf_end > +_binary_dsai_elf_start;
}
inline bool HasKfetch() {
    return _binary_kfetch_elf_start != nullptr &&
           _binary_kfetch_elf_end   != nullptr &&
           +_binary_kfetch_elf_end > +_binary_kfetch_elf_start;
}
inline const uint8_t* KfetchData() { return _binary_kfetch_elf_start; }
inline uint32_t KfetchSize() {
    return (uint32_t)((uintptr_t)_binary_kfetch_elf_end -
                      (uintptr_t)_binary_kfetch_elf_start);
}
// the linux setup's package checker
inline bool HasKapk() {
    return _binary_kapk_elf_start != nullptr && _binary_kapk_elf_end != nullptr &&
           +_binary_kapk_elf_end > +_binary_kapk_elf_start;
}
inline const uint8_t* KapkData() { return _binary_kapk_elf_start; }
inline uint32_t KapkSize() { return (uint32_t)((uintptr_t)_binary_kapk_elf_end - (uintptr_t)_binary_kapk_elf_start); }
inline const uint8_t* DsaiData() { return _binary_dsai_elf_start; }
inline uint32_t DsaiSize() {
    return (uint32_t)((uintptr_t)_binary_dsai_elf_end -
                      (uintptr_t)_binary_dsai_elf_start);
}
// the api key blob is absent from a default build - HasDsaiKey() is the
// only thing that should ever gate reading it.
inline bool HasDsaiKey() {
    return _binary_dsai_key_bin_start != nullptr &&
           _binary_dsai_key_bin_end   != nullptr &&
           +_binary_dsai_key_bin_end > +_binary_dsai_key_bin_start;
}
inline const uint8_t* DsaiKeyData() { return _binary_dsai_key_bin_start; }
inline uint32_t DsaiKeySize() {
    return (uint32_t)((uintptr_t)_binary_dsai_key_bin_end -
                      (uintptr_t)_binary_dsai_key_bin_start);
}

// recovery toolbox accessors - absent unless the tar was staged at build
inline bool HasRecoveryTools() {
    return KAsset::Has("RTOOLS  TAR", _binary_recovery_tools_tar_start, _binary_recovery_tools_tar_end);   // linked in, or read from the KURONO partition on demand
}
inline const uint8_t* RecoveryToolsData() { return KAsset::Data("RTOOLS  TAR", _binary_recovery_tools_tar_start, _binary_recovery_tools_tar_end); }   // on-demand asset
inline uint32_t RecoveryToolsSize() {
    return KAsset::Size("RTOOLS  TAR", _binary_recovery_tools_tar_start, _binary_recovery_tools_tar_end);
}
// true when the tar is linked into the kernel image (not on the partition), so
// the unpacker must use the in-memory copy path rather than reading it back.
inline bool RecoveryToolsEmbedded() {
    return _binary_recovery_tools_tar_start != nullptr &&
           _binary_recovery_tools_tar_end   != nullptr &&
           +_binary_recovery_tools_tar_end > +_binary_recovery_tools_tar_start;
}

// parallel tree-walk test accessors (kurono.findtest=1)
inline bool HasFindtest() {
    return _binary_findtest_elf_start != nullptr &&
           _binary_findtest_elf_end   != nullptr &&
           +_binary_findtest_elf_end > +_binary_findtest_elf_start;
}
inline const uint8_t* FindtestData() { return _binary_findtest_elf_start; }
inline uint32_t FindtestSize() {
    return (uint32_t)((uintptr_t)_binary_findtest_elf_end -
                      (uintptr_t)_binary_findtest_elf_start);
}

// dynamic musl pie accessors
inline bool HasDyntest() {
    return _binary_dyntest_elf_start != nullptr &&
           _binary_dyntest_elf_end   != nullptr &&
           +_binary_dyntest_elf_end > +_binary_dyntest_elf_start;
}
inline const uint8_t* DyntestData() { return _binary_dyntest_elf_start; }
inline uint32_t DyntestSize() {
    return (uint32_t)((uintptr_t)_binary_dyntest_elf_end -
                      (uintptr_t)_binary_dyntest_elf_start);
}

// musl libc.so accessors
inline bool HasMuslLibc() {
    return KAsset::Has("MUSLLIBCSO ", _binary_musl_libc_so_start, _binary_musl_libc_so_end);
}
inline const uint8_t* MuslLibcData() {
    return KAsset::Data("MUSLLIBCSO ", _binary_musl_libc_so_start, _binary_musl_libc_so_end);
}
inline uint32_t MuslLibcSize() {
    return KAsset::Size("MUSLLIBCSO ", _binary_musl_libc_so_start, _binary_musl_libc_so_end);
}

// libfoo.so accessors
inline bool HasLibfoo() {
    return _binary_libfoo_so_start != nullptr &&
           _binary_libfoo_so_end   != nullptr &&
           +_binary_libfoo_so_end > +_binary_libfoo_so_start;
}
inline const uint8_t* LibfooData() { return _binary_libfoo_so_start; }
inline uint32_t LibfooSize() {
    return (uint32_t)((uintptr_t)_binary_libfoo_so_end -
                      (uintptr_t)_binary_libfoo_so_start);
}

} // namespace EmbeddedUserprogs
