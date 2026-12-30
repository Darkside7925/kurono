// media_audio.h: what the music player needs to turn a file into sound
// ring 3 runs /usr/bin/ffmpeg as the decoder and streams its wav output into one kui::Audio
// stream, so long files and every format ffmpeg knows play without being held in memory. the
// in-kernel fallback build cannot run programs: it decodes wav, mp3 and flac itself.
#pragma once
#include <stdint.h>

namespace MpAudio {

bool Start(const char* path, int at_sec);   // replaces what plays; false = see Error()
void Pump();                    // keep the stream fed; cheap, safe every loop pass
void Stop();                    // end the stream and the decoder
void Pause(bool on);
void SetMasterVolume(int pct);  // 0..100 of this stream

bool Active();                  // something is loaded, playing or paused
bool Finished();                // the whole file has been heard
int  PositionMs();
int  DurationMs();              // 0 = not known
const char* Error();            // "" or why the file cannot be played, short

}  // namespace MpAudio

// end of file.
