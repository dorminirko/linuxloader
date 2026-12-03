#ifndef RAW_CONTROLS64_H
#define RAW_CONTROLS64_H

// The g7 games' desktop keys, rebindable from rawcontrols.ini:
//   [RawControls]
//   F1 = Q          ; wherever the game polls F1, Q does it instead
//   1  = NUMPAD1, NUM1
//   P  = none       ; unbound
// The left side is the key the game asks for (its built-in default); the
// right side is comma-separated keys you want to press instead.
// Call g7RawControlsLoad() once, then route the games' key polls through
// g7KeyDown() instead of GetAsyncKeyState().
void g7RawControlsLoad(const char *explicitPath);
int g7KeyDown(int vk);

#endif
