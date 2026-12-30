#pragma once
#include "../kernel/types.h"

// screen-cast service: installs kcastd and starts it when the session bus has a
// client, unpacks the pipewire runtime pack on the first portal request.
namespace KCastService {
    void Install();
    void Start();
}
