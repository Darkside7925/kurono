#pragma once
#include <stdint.h>

namespace FramePacerPolicy {

enum Action { ACT_NONE = 0, ACT_DOWN = 1, ACT_UP = 2 };

class Pacer {
public:
    static const int kMaxLadder = 8;

    // kurono.pace.even (default on), call before Rebuild. base_hz is the panel
    // rate the even rungs divide, 0 = unknown (the cap stands in).
    void SetEven(bool on) { even = on; }
    bool Even() const { return even; }
    void SetBase(uint32_t base_hz) { base = base_hz; }

    // cap_hz = what the user/config asks for, max_output_hz = the highest
    // refresh among the lit outputs (0 = unknown). rebuilds the ladder and
    // resets the adaptive state.
    void Rebuild(uint32_t cap_hz, uint32_t max_output_hz) {
        if (max_output_hz != 0 && cap_hz > max_output_hz) cap_hz = max_output_hz;
        if (cap_hz < kMinHz) cap_hz = kMinHz;
        cap = cap_hz;
        n = 0;
        if (even) {
            const uint32_t b = base ? base : cap_hz;
            for (uint32_t k = 1; b / k >= kMinHz && n < kMaxLadder; k++) {
                if (b / k > cap_hz) continue;
                div[n] = k; ladder[n++] = b / k;
            }
            // no even rate under the cap (a 60 hz pick on a 100 hz panel): the
            // cap itself, as before.
            if (!n) { div[0] = 0; ladder[n++] = cap_hz; }
            base_used = b;
        } else {
            ladder[n++] = cap_hz;
            for (int i = 0; i < 6 && n < kMaxLadder; i++)
                if (kSteps[i] < cap_hz) ladder[n++] = kSteps[i];
        }
        idx = 0;
        period_ns = period_of(0);
        bad_windows = 0;
        up_t_ms = 0;
        good_windows = 0;
        backoff_ms = hold ? 2000u : 10000u;
        up_allowed_ms = 0;
        hold_miss = 0;
        reset_window();
        last_action = ACT_NONE;
        last_from = last_to = ladder[0];
        last_miss_pct = 0;
        last_cost_ns = last_late_ns = 0;
    }

    // kurono.pace.hold=1: a window full of misses only steps the rate down when
    // the over-budget frames were CONSECUTIVE (>= ~50 ms of them), so one slow
    // frame (or a few isolated ones) can never lower the rate, and recovery is
    // quicker (2 clean windows, a 2-20 s retry backoff). off by default.
    void SetHold(bool on) { hold = on; hold_miss = 0; }
    bool Hold() const { return hold; }

    // true when this sample completed a window that changed the rate; the
    // last_* fields then describe the decision for the [hz] line.
    Action OnFrame(uint32_t now_ms, uint64_t cost_ns, uint64_t late_ns,
                   bool continuous, bool real, bool work) {
        if (!real) { reset_window(); bad_windows = 0; return ACT_NONE; }
        if (even) return even_frame(now_ms, cost_ns, late_ns, work);
        if (!continuous) {
            // a gap before a frame that had work says nothing about whether
            // the rate was sustained. an idle fallback frame after a gap is
            // exactly what recovery needs to count, so it starts/continues an
            // idle window instead of resetting it.
            if (work || win_frames > 0) {
                reset_window();
                if (work) return ACT_NONE;
            }
        }

        if (win_start_ms == 0) win_start_ms = now_ms;
        if (work) {
            win_frames++;
            win_cost += cost_ns;
            if (late_ns > win_late_max) win_late_max = late_ns;
            bool over = late_ns > period_ns / 2 || cost_ns > (period_ns * 9) / 10;
            if (over) win_miss++;
            // consecutive over-budget streak for the hold policy. a single good
            // frame clears it: only sustained load moves the rate.
            if (over) { if (hold_miss < 1000000u) hold_miss++; } else hold_miss = 0;
        } else {
            win_idle++;
            hold_miss = 0;
        }

        uint32_t hz = ladder[idx];
        uint32_t win = hz / 2;                 // ~0.5 s of frames
        if (win < 30) win = 30;
        // an idle desktop only gets a fallback frame every ~250 ms, so its
        // window is wall-clock based: 0.5 s of no work is one idle window.
        bool idle_done = (win_frames == 0 && win_idle > 0 && (uint32_t)(now_ms - win_start_ms) >= 500u);
        if (!idle_done && win_frames + win_idle < win) return ACT_NONE;

        uint32_t now = now_ms;
        uint64_t mean_cost = win_frames ? win_cost / win_frames : 0;
        uint32_t miss_pct = win_frames ? (win_miss * 100) / win_frames : 0;
        uint32_t misses = win_miss;
        uint64_t late_max = win_late_max;
        uint32_t work_frames = win_frames;
        bool idle_only = (win_frames == 0);
        reset_window();

        // a handful of isolated slow frames (a window opening, one toast) is
        // not sustained load: require at least 4 misses in the window too.
        // under hold the misses must also be consecutive: ~50 ms of them at the
        // current rate (hz/20 frames, at least 8).
        uint32_t need_streak = hz / 20;
        if (need_streak < 8) need_streak = 8;
        bool sustained = !hold || hold_miss >= need_streak;
        if (!idle_only && sustained && misses >= 4 && miss_pct >= 25 && idx + 1 < n) {
            // the machine is not keeping up: one step down. the next try at the
            // higher rate waits a backoff that doubles each time (10 s .. 60 s),
            // so a marginal rate cannot oscillate.
            last_action = ACT_DOWN;
            last_from = hz;
            idx++;
            last_to = ladder[idx];
            last_miss_pct = miss_pct;
            last_cost_ns = mean_cost;
            last_late_ns = late_max;
            period_ns = 1000000000ull / ladder[idx];
            good_windows = 0;
            hold_miss = 0;
            up_allowed_ms = now + backoff_ms;
            if (backoff_ms < (hold ? 20000u : 60000u)) backoff_ms *= 2;
            return ACT_DOWN;
        }

        if (idx > 0) {
            // recovery against the HIGHER rate's budget. frames that had work
            // must cost under half of it; an all-idle window is free capacity.
            // load dropping recovers in 4 clean windows (~2 s), a pure idle
            // desktop in 8 (~4 s), and idle recovery may bypass the backoff a
            // step-down left behind.
            bool allowed = idle_only || (int32_t)(now - up_allowed_ms) >= 0;
            uint64_t up_period = 1000000000ull / ladder[idx - 1];
            bool cost_ok = idle_only || (mean_cost * 2 < up_period);
            if (allowed && miss_pct == 0 && cost_ok) {
                // hold recovers in half the windows: the down-step already needed
                // a sustained miss streak, so a clean window is strong evidence.
                //
                int need = hold ? (idle_only ? 4 : 2) : (idle_only ? 8 : 4);
                if (++good_windows >= need) {
                    last_action = ACT_UP;
                    last_from = hz;
                    idx--;
                    last_to = ladder[idx];
                    last_miss_pct = miss_pct;
                    last_cost_ns = mean_cost;
                    last_late_ns = late_max;
                    (void)work_frames;
                    period_ns = 1000000000ull / ladder[idx];
                    good_windows = 0;
                    return ACT_UP;
                }
                return ACT_NONE;
            }
        }
        good_windows = 0;
        last_miss_pct = miss_pct;
        last_cost_ns = mean_cost;
        last_late_ns = late_max;
        return ACT_NONE;
    }

    uint32_t CapHz() const { return ladder[0]; }
    uint32_t CurrentHz() const { return ladder[idx]; }
    uint64_t PeriodNs() const { return period_ns; }

    // last decision, for the single [hz] log line.
    Action LastAction() const { return last_action; }
    uint32_t LastFromHz() const { return last_from; }
    uint32_t LastToHz() const { return last_to; }
    uint32_t LastMissPct() const { return last_miss_pct; }
    uint64_t LastCostNs() const { return last_cost_ns; }
    uint64_t LastLateNs() const { return last_late_ns; }

    // the ladder step just below `hz`, 0 when none. used by callers that want
    // to show what the adaptive policy can do next.
    static uint32_t SnapDown(uint32_t hz) {
        if (hz < kMinHz) return kMinHz;
        for (int i = 0; i < 6; i++) if (kSteps[i] <= hz) return kSteps[i];
        return kMinHz;
    }

private:
    static const uint32_t kMinHz = 60;
    static const uint32_t kWindowMs = 500;

    uint64_t period_of(int i) const {
        if (even && div[i]) return (uint64_t)div[i] * 1000000000ull / base_used;
        return 1000000000ull / ladder[i];
    }

    Action change(int to, uint32_t now, uint64_t mean, uint64_t late, uint32_t pct, Action a) {
        last_action = a;
        last_from = ladder[idx];
        idx = to;
        last_to = ladder[idx];
        last_miss_pct = pct;
        last_cost_ns = mean;
        last_late_ns = late;
        period_ns = period_of(idx);
        good_windows = bad_windows = 0;
        (void)now;
        return a;
    }

    // one sample under even rates. windows are wall clock (500 ms), so frames
    // paced by 145 pointer reports a second count like any others.
    Action even_frame(uint32_t now, uint64_t cost_ns, uint64_t late_ns, bool work) {
        if (win_start_ms == 0) win_start_ms = now ? now : 1;
        if (work) {
            win_frames++;
            if (late_ns > win_late_max) win_late_max = late_ns;
            if (cost_ns > (period_ns * 9) / 10) win_miss++;
            else win_cost += cost_ns;   // only frames that fit: one spike does not veto recovery
        } else win_idle++;
        if ((uint32_t)(now - win_start_ms) < kWindowMs) return ACT_NONE;

        const uint32_t frames = win_frames, misses = win_miss;
        const uint64_t mean = frames > misses ? win_cost / (frames - misses) : 0;
        const uint64_t late = win_late_max;
        const uint32_t pct = frames ? misses * 100 / frames : 0;
        reset_window();
        last_miss_pct = pct;
        last_cost_ns = mean;
        last_late_ns = late;

        // sustained load: a quarter of the frames and at least 6 of them over
        // budget, two windows in a row. a hiccup is one window at most.
        const bool bad = misses >= 6 && pct >= 25;
        if (bad) {
            good_windows = 0;
            if (++bad_windows >= 2 && idx + 1 < n) {
                // stepped up moments ago and it did not hold: wait longer before
                // the next try (2, 4, 8 s), so a marginal rate cannot flap.
                if (up_t_ms && (uint32_t)(now - up_t_ms) < 4000u) {
                    up_allowed_ms = now + even_backoff_ms;
                    if (even_backoff_ms < 8000u) even_backoff_ms *= 2;
                } else {
                    even_backoff_ms = 2000u;
                    up_allowed_ms = now;
                }
                return change(idx + 1, now, mean, late, pct, ACT_DOWN);
            }
            return ACT_NONE;
        }
        bad_windows = 0;
        if (up_t_ms && (uint32_t)(now - up_t_ms) >= 10000u) even_backoff_ms = 2000u;
        if (idx == 0) return ACT_NONE;
        // clean: at most one in ten over (one stray frame always passes) and the
        // rest cost under 70% of the higher rate's budget.
        const bool clean = (misses <= 1 || pct < 10) && mean * 10 < period_of(idx - 1) * 7;
        if (!clean) { good_windows = 0; return ACT_NONE; }
        if (++good_windows >= 2 && (frames == 0 || (int32_t)(now - up_allowed_ms) >= 0)) {
            up_t_ms = now ? now : 1;
            return change(idx - 1, now, mean, late, pct, ACT_UP);
        }
        return ACT_NONE;
    }
    static const uint32_t kSteps[6];

    uint32_t cap = 60;
    uint32_t ladder[kMaxLadder] = { 60 };
    int n = 1;
    int idx = 0;
    uint64_t period_ns = 16666667ull;
    bool hold = false;            // kurono.pace.hold
    bool even = true;             // kurono.pace.even
    uint32_t base = 0, base_used = 60;
    uint32_t div[kMaxLadder] = { 1 };
    int bad_windows = 0;
    uint32_t up_t_ms = 0, even_backoff_ms = 2000;
    uint32_t hold_miss = 0;       // consecutive over-budget work frames

    uint32_t win_frames = 0, win_idle = 0, win_miss = 0;
    uint32_t win_start_ms = 0;
    uint64_t win_cost = 0, win_late_max = 0;
    int good_windows = 0;
    uint32_t up_allowed_ms = 0;
    uint32_t backoff_ms = 10000;

    Action last_action = ACT_NONE;
    uint32_t last_from = 60, last_to = 60, last_miss_pct = 0;
    uint64_t last_cost_ns = 0, last_late_ns = 0;

    void reset_window() { win_frames = win_idle = win_miss = 0; win_start_ms = 0; win_cost = win_late_max = 0; }
};

const uint32_t Pacer::kSteps[6] = { 240, 165, 144, 120, 90, 60 };

// frame starts on a display whose vertical blanks are known (FramePacer::VblankSource).
// the even grid of the asked rate is kept unrounded, each frame starts just after the
// vblank nearest to it and never twice in one refresh: 240 on a 240 hz panel is every
// refresh, 165 is 1, 2, 1, 1, 2 ... refreshes. after an idle gap the first frame starts
// at once.
struct VblankGrid {
    static const uint64_t kAfterNs = 80000;    // the flip is taken at the blank itself
    uint64_t want = 0, last = 0;
    void Reset() { want = last = 0; }
    uint64_t Due(uint64_t now, uint64_t period, uint64_t blank, uint64_t refresh) {
        if (!refresh) return now;
        if (period < refresh) period = refresh;
        if (!want || now > last + 2 * period || blank + 4 * refresh < last) {
            want = last = blank;
            return now;
        }
        want += period;
        if (want + refresh < now) want = blank;
        int64_t d = (int64_t)(want - blank), r = (int64_t)refresh;
        int64_t k = d >= 0 ? (d + r / 2) / r : -((-d + r / 2) / r);
        uint64_t q = blank + (uint64_t)(k * r);
        if (q < last + refresh / 2) { q += refresh; want = q; }
        last = q;
        return q + kAfterNs;
    }
};

}  // namespace FramePacerPolicy

// end of file.
