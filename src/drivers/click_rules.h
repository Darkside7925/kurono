#pragma once
// what counts as a double click, one rule for desktop icons, kui windows, Files and the media player.
#include <stdint.h>
static const uint32_t CLICK_DOUBLE_MS = 500;   // press to press, taken where the driver saw the press
static const int      CLICK_DOUBLE_PX = 10;    // and no further apart than this, each way
