#pragma once
//  kurono os - settings: the picture of a user, wherever Settings shows one
#include <stdint.h>

namespace UserPic {
    // user = index in UserManager::users. size in pixels, the theme gives the shape
    void Draw(int user, int x, int y, int size, int alpha = 255);
    // any choice before it is made: an avatar id (0..15) with the name its initial comes from
    void DrawId(int id, const char* name, int x, int y, int size, int alpha = 255);
    int  Radius(int size);       // half the side for a circle, small for the square of Press
    // the picture just chosen, 256 x 256: shown at once, before the system has it
    void SetOwn(const uint32_t* px);
}
// end of file.
