#pragma once
#include "../kernel/types.h"

// the mode is set by the boot loader, only the retrace wait lives here
class DisplayController {
public:
    static void WaitVSync();
};