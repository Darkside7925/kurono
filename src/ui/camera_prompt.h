// the camera question (allow once, always, never) and the in-use pill.
#pragma once

namespace CameraPrompt {
    bool IsActive();
    bool QuestionActive();
    void Render();
    bool HandleClick(int mx, int my);
    bool HandleKey(int key);
    bool HandleKeys();
    bool HandleEsc();
}
