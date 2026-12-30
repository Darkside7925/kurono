#pragma once
#include <stdint.h>
// when a touchpad tap is not meant as a click. the driver container calls every touch under 180 ms and
// 1.4 mm a tap, which made a brushing palm or a finger set down again click into other windows.
namespace TapGuard {
constexpr uint64_t TYPING_MS = 400;   // since the last typed character
constexpr uint64_t MOVING_MS = 150;   // since the pointer last moved by this pad
enum Why { OK = 0, TYPING = 1, MOVING = 2 };
inline Why Judge(uint64_t now, uint64_t typed, uint64_t moved) {
    if (typed && now >= typed && now - typed < TYPING_MS) return TYPING;
    if (moved && now >= moved && now - moved < MOVING_MS) return MOVING;
    return OK;
}
}
