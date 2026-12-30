#pragma once
#include "../kernel/types.h"

//  the microphone's switch and answers (linux/privacy.*). the pulse server looks
//  at them before every packet, so a change needs no message to it.

namespace Privacy { struct Store; }

namespace MicPrivacy {
Privacy::Store& Answers();
bool Enabled();
void SetEnabled(bool on);
bool InUse();
int  AppCount();
bool AppAt(int i, char* path, int cap, int* verdict);
bool SetAppVerdict(const char* path, int verdict);    // the caller speaks for the person at the screen
}
