#pragma once

#include <cstdint>

namespace rex {
class Runtime;
}

// photo_mode.cpp: photos and filters for the free camera's photo mode.
namespace photo_mode {

// SimpsonsApp: the keys (take a photo, next filter) and where photos go.
void Init(rex::Runtime* runtime);
void Shutdown();

// freecam.cpp, game thread: each simulation tick, whether the photo mode is
// on (the filter is shown only then).
void Tick(bool photo_mode_on);
// freecam.cpp, game thread: user 0's newly pressed buttons while the photo
// mode is on (D-pad down takes a photo, left and right change the filter).
void Buttons(uint16_t pressed);

// Any thread: saves the picture last shown as a PNG in the photos folder.
void TakePhoto();

}  // namespace photo_mode
