#pragma once
// a lightweight spinlock. the lock is a uint32_t word taken with `lock; xchg`, the cheapest test and
// set on x86_64. Lock() spins and leaves the interrupt flag to the caller. LockIrqSave(out) clears IF
// and returns the previous state. SpinLockGuard saves and restores rflags, so one critical section
// works with and without interrupts already off, for example in nested irq handlers.

#include "../kernel/types.h"
// lockdep-lite hooks (kurono.lockcheck). kernel builds are freestanding; the
// ring-3 (musl, hosted) builds reuse this header but do not link the kernel
// checker, so the hooks compile away there.
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__
#define KURONO_NO_LOCKCHECK 1
#else
#include "lockcheck.h"
#define KURONO_LC_ACQ(lock)  if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnAcquire((lock), (uint64_t)__builtin_return_address(0))
#define KURONO_LC_REL(lock)  if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnRelease((lock))
#endif

class Spinlock {
public:
    constexpr Spinlock() : value_(0), owner_pid_(0) {}

    inline void Lock() {
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&value_, &expected, 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
#ifndef KURONO_NO_LOCKCHECK
                KURONO_LC_ACQ(this);
#endif
                return;
            }
            // Test-then-test-and-set: cache-friendly spin with pause hint.
            // Pause throttles the speculative pipeline to reduce memory
            // traffic and wake-up latency on the unlock side.
            do {
                __asm__ __volatile__("pause" ::: "memory");
            } while (__atomic_load_n(&value_, __ATOMIC_RELAXED) != 0);
        }
    }

    inline bool TryLock() {
        uint32_t expected = 0;
        bool ok = __atomic_compare_exchange_n(&value_, &expected, 1u, false,
                                              __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
#ifndef KURONO_NO_LOCKCHECK
        if (ok) KURONO_LC_ACQ(this);
#endif
        return ok;
    }

    inline void Unlock() {
#ifndef KURONO_NO_LOCKCHECK
        KURONO_LC_REL(this);
#endif
        __atomic_store_n(&owner_pid_, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&value_, 0u, __ATOMIC_RELEASE);
#ifndef KURONO_NO_LOCKCHECK
        if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnReleased();   // another cpu gets in here
#endif
    }

    // IRQ-save variant: writes the prior IF state into out_flags so the
    // matching UnlockIrqRestore() can correctly restore (or leave clear).
    // We snapshot rflags, disable IF, then attempt acquire; on contention
    // we briefly re-enable IF while spinning so the timer IRQ keeps
    // firing - otherwise lock contention spikes scheduler latency.
    inline void LockIrqSave(uint64_t* out_flags) {
        uint64_t flags;
        __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&value_, &expected, 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                break;
            }
            if (flags & 0x200ULL) {
                __asm__ __volatile__("sti" ::: "memory");
            }
            do {
                __asm__ __volatile__("pause" ::: "memory");
            } while (__atomic_load_n(&value_, __ATOMIC_RELAXED) != 0);
            __asm__ __volatile__("cli" ::: "memory");
        }
#ifndef KURONO_NO_LOCKCHECK
        KURONO_LC_ACQ(this);
#endif
        if (out_flags) *out_flags = flags;
    }

    inline void UnlockIrqRestore(uint64_t flags) {
        Unlock();
        if (flags & 0x200ULL) {
            __asm__ __volatile__("sti" ::: "memory");
        }
    }

    inline bool IsLocked() const {
        return __atomic_load_n(&value_, __ATOMIC_ACQUIRE) != 0;
    }

private:
    volatile uint32_t value_;
    volatile uint32_t owner_pid_; // diagnostic only - set by RAII guard
};

// RAII helper.  Disables interrupts and acquires the spinlock on
// construction, restores rflags on destruction.  Safe to nest because
// each guard saves the prior IF state independently.
class SpinLockGuard {
public:
    explicit SpinLockGuard(Spinlock& lock) : lock_(&lock), flags_(0) {
        lock_->LockIrqSave(&flags_);
    }
    ~SpinLockGuard() {
        if (lock_) lock_->UnlockIrqRestore(flags_);
    }
    SpinLockGuard(const SpinLockGuard&)            = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;

private:
    Spinlock* lock_;
    uint64_t  flags_;
};

// RAII acquire without cli/sti - for long critical sections on the BSP
// where IRQ handlers must keep firing (PIT, device IRQs).  Only safe if
// no interrupt or exception path ever tries to take the *same* lock
// (would deadlock on re-entrancy).  Kernel-process mutual exclusion only.
class SpinLockCpuGuard {
public:
    explicit SpinLockCpuGuard(Spinlock& lock) : lock_(&lock) { lock_->Lock(); }
    ~SpinLockCpuGuard() {
        if (lock_) lock_->Unlock();
    }
    SpinLockCpuGuard(const SpinLockCpuGuard&)            = delete;
    SpinLockCpuGuard& operator=(const SpinLockCpuGuard&) = delete;

private:
    Spinlock* lock_;
};
