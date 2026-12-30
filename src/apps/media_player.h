#pragma once
//  kurono os - media player: the music library and its player
#include "../kui/kui.h"
#include "../kernel/types.h"

#define MP_MAX_TRACKS 192

struct PlaylistEntry {
    char path[240];
    char name[96];      // the file name without its ending
    char kind[8];       // "MP3", "M4A" ...
};

class MediaPlayerApp {
public:
    static void Open();                       // the library
    static void Open(const char* file_path);  // play a file, its folder becomes the list
    static void Close();
    static bool IsOpen();

    // playback
    static void Play();
    static void Pause();
    static void Stop();
    static void Next();
    static void Previous();
    static void Seek(int position_pct);      // 0-100
    static void SetVolume(int vol_pct);      // 0-100
    static int  GetVolume();

    // now-playing snapshot for shell surfaces (control center). title is the
    // current file name, empty when nothing is loaded.
    static bool NowPlayingActive();
    static const char* NowPlayingTitle();
    static int  NowPlayingProgress();        // 0-100
    static bool IsPlayingNow();
    static bool IsPausedNow();
    static void TogglePlayback();

    // window callbacks
    static void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now_ms);
    static bool OnEvent(kui::Window& w, const kui::Event& e);
    static void OnTick(kui::Window& w, uint32_t now_ms);
    static void WindowGone(kui::Window* who);    // the kui window was destroyed

    static int  win_id;
};

// end of file.
