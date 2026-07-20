#pragma once

#include <cstdint>

#include "chigo96_decoder.h"

namespace irlearn {

// Show the boot menu. KEY1 starts the guided SH/XH learning campaign and KEY2
// enters the ordinary receiver without changing the decoder configuration.
void begin();

// Call after M5.update() on every loop iteration.
void update();

bool normalMode();
bool waitingForFrame();

// Returns true only when the frame passed all quality/action checks and was
// added to the labeled dataset. Full RMT captures are never accepted.
bool handleFrame(const chigo96::Frame& frame, bool hardwareBufferFull);

// Report a capture that did not pass the SH/XH decoder. Rejections are counted
// silently on serial but the display provides distance/aiming guidance.
void noteRejectedCapture();

const char* currentAction();

}  // namespace irlearn
