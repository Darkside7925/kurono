#pragma once
#include "../kernel/types.h"

namespace KVID {

static constexpr uint32_t kMagic   = 0x44495652;  // 'KVID' little-endian read
static constexpr uint32_t kVersion = 1;
static constexpr uint32_t kFlagHasAudio = 1u << 0;

struct Header {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint16_t width;
    uint16_t height;
    uint32_t frame_count;
    uint16_t fps_num;
    uint16_t fps_den;
    uint32_t audio_sample_rate;
    uint16_t audio_channels;
    uint16_t audio_bits_per_sample;
    uint32_t index_offset;
    uint32_t index_count;
    uint64_t reserved;
} __attribute__((packed));

struct IndexEntry {
    uint32_t offset;
    uint32_t video_size;
    uint32_t audio_offset;
    uint32_t audio_size;
    uint64_t dts_us;
    uint64_t reserved;
} __attribute__((packed));

struct File {
    const uint8_t*    data;        // borrowed
    uint32_t          size;
    Header            hdr;
    const IndexEntry* index;       // points into data, no copy
};

// open / validate the file.  returns false on bad magic / truncation.
bool Open(const uint8_t* data, uint32_t size, File& out);

// duration of the file in milliseconds.
uint32_t DurationMs(const File& f);

// pointer to the jpeg payload of frame N + its size; returns nullptr on
// out-of-range.
const uint8_t* GetFrameJpeg(const File& f, uint32_t frame_idx, uint32_t* out_size);

// pointer to the audio chunk for frame N; nullptr if no audio in file.
const uint8_t* GetFrameAudio(const File& f, uint32_t frame_idx, uint32_t* out_size);

// frame index nearest to a given millisecond timestamp (binary search).
uint32_t FrameAtMs(const File& f, uint32_t ms);

} // namespace KVID
