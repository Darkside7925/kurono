// kui_finger.h: a page that follows two fingers on the touchpad and runs on when they lift
// the pad reports about 125 times a second, the screen draws 240: each reported step is laid out over the time one
// report lasts, so every frame gets its own position. nothing is smoothed beyond that, the page is where the finger
// was one report ago. header only.
#pragma once
#include <stdint.h>

namespace kui {

struct Finger {
    enum Mode : uint8_t { REST, FOLLOW, RUN };
    Mode     mode;
    float    from, to, max;          // px
    uint64_t t0;                     // when the last report came, or the run began (us)
    float    every;                  // us one report lasts, averaged
    float    v;                      // px per second at the start of the run
    float    reach;                  // px the run covers in all
    struct Rep { uint64_t t; float px; } rep[8];
    int      nrep;

    static constexpr float TAU = 0.325f;   // seconds: how fast a run dies out
    static float decay(float x) { float y = 1.0f + x / 256.0f; for (int i = 0; i < 8; i++) y *= y; return 1.0f / y; }
    static float lim(float p, float m) { return p < 0 ? 0 : (p > m ? m : p); }

    float At(uint64_t now) const {
        if (mode == FOLLOW) {
            float k = now > t0 && every > 0 ? (float)(now - t0) / every : 0.0f;
            return k >= 1.0f ? to : from + (to - from) * k;
        }
        if (mode == RUN) {
            float s = now > t0 ? (float)(now - t0) * 1e-6f : 0.0f;
            return lim(from + reach * (1.0f - decay(s / TAU)), max);
        }
        return to;
    }
    float Speed(uint64_t now) const {
        if (mode == RUN) return reach / TAU * decay((now > t0 ? (float)(now - t0) * 1e-6f : 0.0f) / TAU);
        return 0;
    }
    // a report: the page moves by px. pos is where it is now
    void Move(float px, float pos, float m, uint64_t now) {
        max = m;
        float cur = mode == REST ? pos : At(now);
        bool first = mode != FOLLOW || now - t0 > 60000u;
        if (first) { to = cur; nrep = 0; every = every > 0 ? every : 8000.0f; }
        else { float d = (float)(now - t0); if (d < 2000.0f) d = 2000.0f; if (d > 20000.0f) d = 20000.0f; every += (d - every) * 0.2f; }
        from = cur; to = lim(to + px, m); t0 = now; mode = FOLLOW;
        if (nrep == 8) { for (int i = 1; i < 8; i++) rep[i - 1] = rep[i]; nrep = 7; }
        rep[nrep].t = now; rep[nrep].px = px; nrep++;
    }
    // the fingers are up: run on with the speed of the last tenth of a second, or stay
    void Lift(uint64_t now) {
        if (mode != FOLLOW) return;
        float cur = At(now), sum = 0; uint64_t a = 0; int n = 0;
        for (int i = nrep - 1; i >= 0 && now - rep[i].t < 100000u; i--) { a = rep[i].t; sum += rep[i].px; n++; }
        bool still = !n || now - rep[nrep - 1].t > 50000u;
        float span = n ? (float)(rep[nrep - 1].t - a) * 1e-6f + every * 1e-6f : 1.0f;
        v = still || n < 3 ? 0.0f : sum / span;
        if (v > 8000.0f) v = 8000.0f;
        if (v < -8000.0f) v = -8000.0f;
        if (v < 60.0f && v > -60.0f) v = 0.0f;
        from = cur; reach = (to - cur) + v * TAU; t0 = now; mode = RUN;
    }
    void Stop(uint64_t now) { to = At(now); mode = REST; }
    // still moving, or a report may come any moment
    bool Busy(uint64_t now) {
        if (mode == FOLLOW) return now - t0 < (uint64_t)every + 1000u;
        if (mode != RUN) return false;
        float p = At(now), left = lim(from + reach, max) - p;
        if ((left < 0.4f && left > -0.4f) || (p <= 0 && reach < 0) || (p >= max && reach > 0)) { to = lim(from + reach, max); mode = REST; return false; }
        return true;
    }
};

}  // namespace kui

// end of file.
