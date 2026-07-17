#pragma once

#include <stddef.h>
#include <stdint.h>

enum class MokuState : uint8_t {
  Idle = 0,
  Happy = 1,
  Listening = 2,
  Working = 3,
  Angry = 4,
  Dizzy = 5,
  Sleepy = 6,
  Sleeping = 7,
  Waking = 8,
  Count = 9
};

struct MokuFrame {
  const uint8_t* png;
  size_t size;
};

struct MokuAnimation {
  const char* name;
  const MokuFrame* frames;
  uint8_t frameCount;
  uint8_t fps;
  bool loop;
  MokuState nextState;
};

extern const MokuAnimation kMokuAnimations[];
extern const size_t kMokuAnimationCount;
