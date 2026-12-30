// battery_history: the battery level over the last 24 h, one sample a minute,
// kept across reboots in /etc/kurono/battery_history. the Settings page draws
// it as a graph from 10-minute buckets; the exact 1-minute samples stay in the
// ring. the sampler is a kernel process (PowerSaver), never interrupt context.
//
#pragma once
#include "../kernel/types.h"

namespace BatteryHistory {

    static const int SAMPLES = 1440;   // 24 h at one a minute
    static const int BUCKETS = 144;    // 10 min each, what the graph draws

    struct Sample {
        uint32_t unix_min;   // unix seconds / 60, 0 when the clock is unknown
        uint8_t  pct;        // 0..100
        uint8_t  chg;        // any part of the minute was charging
    };

    // load the persisted file. call once at boot, after KVFS::Init.
    void Init();
    // add one 1-minute sample (the sampler calls this each minute; tests/seed too).
    // samples in the same unix minute replace the newest one, unless unix_s is 0.
    void AddSample(int pct, bool charging, uint32_t unix_s);
    // stored 1-minute samples, index 0 = oldest.
    int  Count();
    bool Get(int i, Sample* out);
    // 10-minute buckets for the graph, index 0 = oldest.
    int  BucketCount();
    bool Bucket(int i, int* avg_pct, bool* any_charging);
    // unix minute of the oldest stored sample, 0 when the clock was unknown.
    uint32_t FirstUnixMinute();
    // write the whole ring to the persistent file.
    void Save();
    void Clear();
    // a plausible 24 h cycle for screenshots: charge, then discharge.
    void Seed24h();

}  // namespace BatteryHistory

// end
