// the first /dev/dri server: card0 and renderD128. kld_dri.cpp is compiled twice,
// one whole set of state per graphics container; kld_dri_two.cpp is the front
// everybody calls.
#define KldDri KldDriA
#include "kld_dri.cpp"
