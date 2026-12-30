#ifndef KURONO_AUDIO_PULSE_SERVER_H
#define KURONO_AUDIO_PULSE_SERVER_H

#include "../kernel/types.h"


namespace PulseServer {

    static const int PA_MAX_CLIENTS = 16;
    static const int PA_MAX_STREAMS_PER_CLIENT = 8;

    void Init();

    // the client pacing pass. for each live playback stream it sends PA_COMMAND_REQUEST
    // for the bytes consumed since the last pass, from the audio process, never an interrupt.
    void Pace();
    // the part of Pace() that needs the linux layer's lock: programs that ended, answers to
    // the microphone question. Pace() itself runs right behind the pump and waits for
    // nobody. kurono.pulse.fastpace=0: both in the audiopace process, as before.
    void Housekeep();
    bool FastPace();
    void SetFastPace(bool on);

    int  ListenSd();
    int  ClientCount();
    int  StreamCount();
}

#endif
