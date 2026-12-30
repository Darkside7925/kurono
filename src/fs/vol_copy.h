#pragma once
#include "../kernel/types.h"

class Ext4Vol;

// copies everything on one ext4 volume to another and compares the two
namespace VolCopy {

struct Stats {
    uint32_t files, dirs, links, skipped;   // skipped: sockets, pipes and devices, programs make them again
    uint32_t nodes;                         // what Copy met, a file with two names once
    uint64_t bytes;
    char     bad[256];                      // the first path that could not be copied or differs
};

bool Copy(Ext4Vol* from, Ext4Vol* to, Stats* st);
// owner, rights, time, size, link text and every byte. reads only.
bool Same(Ext4Vol* from, Ext4Vol* to, Stats* st);

}
