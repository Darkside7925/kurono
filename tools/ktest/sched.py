# sched.py: runs ktest's jobs, as many at once as the PC takes, longest first.
import os, time, threading
import klib


class Job:
    def __init__(self, key, fn, prio=0.0, gb=0.6, deps=(), freeze=False, solo=False, cpu=1.5):
        self.key, self.fn, self.prio, self.gb, self.deps, self.freeze = key, fn, prio, gb, set(deps), freeze
        self.solo, self.cpu = solo, cpu


def _cpu():
    v = [int(x) for x in open('/proc/stat').readline().split()[1:9]]
    return sum(v), v[3] + v[4]


class Pool:
    """cap: at most so many jobs. gated: also watch load and free memory"""
    SPACE, FRESH = 0.5, 12.0      # seconds between starts; how long a new machine's memory does not show yet

    def __init__(self, cap, gated=True):
        self.cap, self.gated = cap, gated
        self.busy_max = float(os.environ.get('KTEST_BUSY', '0.75'))
        self.spare = float(os.environ.get('KTEST_SPARE_GB', '1.5'))
        # the cores the running machines will want, counted before the load shows it. Without that,
        # 30 boots started on a quiet PC made a load of 51 on 20 cores, and pages that never opened
        # starved the kernels.
        self.cores = float(os.environ.get('KTEST_CORES_SHARE', '0.8')) * (os.cpu_count() or 4)
        self.cv = threading.Condition()
        self.running, self.done, self.errors = {}, set(), []
        self.busy, self.last, self.peak = 0.0, _cpu(), 0

    def _sample(self):
        now = _cpu()
        if now[0] - self.last[0] >= 100 * (os.cpu_count() or 1):       # about a second
            self.busy = 1 - (now[1] - self.last[1]) / (now[0] - self.last[0])
            self.last = now

    def _fits(self, j):
        if not self.running:
            return True
        if j.solo or any(x.solo for x, _ in self.running.values()):
            return False
        if len(self.running) >= self.cap or (j.freeze and sum(x.freeze for x, _ in self.running.values()) >= 8):
            return False
        if not self.gated:
            return True
        if sum(x.cpu for x, _ in self.running.values()) + j.cpu > self.cores:
            return False
        fresh = sum(x.gb for x, t in self.running.values() if time.time() - t < self.FRESH)
        return self.busy < self.busy_max and klib.mem_available_gb() - fresh - j.gb > self.spare

    def _go(self, j):
        try:
            j.fn()
        except BaseException as e:
            self.errors.append('%s: %r' % (j.key, e))
        finally:
            with self.cv:
                del self.running[j.key]
                self.done.add(j.key)
                self.cv.notify_all()

    def run(self, jobs):
        pending = sorted(jobs, key=lambda j: -j.prio)
        start = 0.0
        with self.cv:
            while pending or self.running:
                self._sample()
                if pending and time.time() - start >= (self.SPACE if self.gated else 0):
                    j = next((x for x in pending if x.deps <= self.done and self._fits(x)), None)
                    if j:
                        pending.remove(j)
                        start = time.time()
                        self.running[j.key] = (j, start)
                        self.peak = max(self.peak, len(self.running))
                        threading.Thread(target=self._go, args=(j,), daemon=True).start()
                        continue
                    if not self.running:
                        raise RuntimeError('jobs wait for something that never comes: %s' % [x.key for x in pending])
                self.cv.wait(0.2)
