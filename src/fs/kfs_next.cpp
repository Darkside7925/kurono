// the second KFS instance: the snapshot a save builds next to the one in use.
// the same code as kfs.cpp with its own caches, so reads of the mounted volume
// (lazy files) and the writer never share state.
#include "kfs.h"
#define KFS KFSNext
#include "kfs.cpp"
// end of file.
