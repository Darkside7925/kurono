#pragma once
// screenshot walk through every theme and shell scene (kurono.themetour=).
namespace ThemeTour {
void Configure(const char* themes, const char* scenes, int hold_ms);
bool Running();
void Tick();   // gui loop body: opens and closes things
bool Step();   // gui loop, after Theme::Step: true when it owned this frame
}
