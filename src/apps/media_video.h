// media_video.h: the picture side of the player (ring 3 only). /usr/bin/ffmpeg decodes to raw
// yuv frames, a reader thread keeps a few ready, the window shows the one the sound's clock
// asks for and scales it on several cpus.
#pragma once
#include <stdint.h>

namespace MpVideo {

struct Info {
    int  dur_ms;                  // 0 = not known
    int  w, h;                    // 0 = no picture
    char fps[12];
    char vcodec[16], acodec[16];  // "" = no such stream
    int  hdr;                     // 0 no, 1 hlg, 2 pq
};

bool Probe(const char* path, Info* out);          // false: not a media file; blocks a moment
// the same without waiting, one file at a time, for the lengths in the list
bool LengthBusy();
bool LengthStart(const char* path);
bool LengthPoll(int* ms);
// a small picture of a video for the list, the same way, one at a time
enum { THUMB_W = 48, THUMB_H = 27 };
bool ThumbStart(const char* path);
bool ThumbPoll(uint32_t* argb, bool* got);        // true when it has finished; got = there is a picture
bool ThumbBusy();
bool VideoCodecOk(const char* c);
bool AudioCodecOk(const char* c);

// max_w x max_h is the screen, bytes_per_s what the pipe may carry: a bigger source is shrunk by ffmpeg.
bool Start(const char* path, const Info& in, int at_ms, int max_w, int max_h, uint32_t bytes_per_s);
void Stop();
// the frame due at `clock_ms`: Due picks it (late ones are given up) and says its size fitted into
// dw x dh, Draw converts it straight into the window's pixels. new_one = it was not shown yet.
bool Due(int clock_ms, int dw, int dh, int* ow, int* oh, bool* new_one);
void Draw(uint32_t* dst, int stride_px, int ow, int oh);
int  NextDueMs(int clock_ms);                     // when to look again
bool Ended();                                     // the last frame has been shown
bool Failed();                                    // nothing came out of the decoder
int  WakeFd();                                    // readable when a frame arrives
void Drain();                                     // the wake has been seen
struct Cost { uint32_t convert_us, convert_n, pipe_us, frames_in; };
void Costs(Cost* c);    // per stage since the last call: converting, and getting a frame out of the decoder
void Stats(uint32_t* shown, uint32_t* dropped);
int  LagMs(int clock_ms);                         // how far the shown picture is behind

}  // namespace MpVideo

// end of file.
