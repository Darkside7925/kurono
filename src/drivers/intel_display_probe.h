#pragma once
#include "../kernel/types.h"

// stage 0 is a read-only probe of what the firmware left programmed. every line
// starts with [igpu], and gpuprobe reruns it in the terminal.
namespace IntelDisplayProbe {

// run the probe. lines go to the serial log, and are also appended to
// out (when out is non-null). returns the number of bytes written to out.
// harmless without an intel gpu: logs one line and returns.
int Run(char* out, int maxo);

// refresh in millihertz that the last Run computed from the pipe timings for
// the live pipe showing a w x h mode (else the first live pipe), 0 if none.
// returns stored values only; no register access.
uint32_t RefreshMilliHz(uint32_t w, uint32_t h);

// the identity-mapped bar0 register window when the last Run found a
// display version 14 engine in d0 with pw_1 up, else nullptr. used by the
// stage 1 aux probe (intel_dp_aux.cpp) so it never maps bar0 itself.
volatile uint8_t* Mmio();

}

// end of file.
