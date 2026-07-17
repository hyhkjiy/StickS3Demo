#include <Arduino.h>
#include <M5Unified.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "moku_images.h"

namespace {

// Audio thresholds are deliberately centralized here because they require
// calibration with the real StickS3 microphone, desk, keyboard, and room.
constexpr uint32_t kMicSampleRate = 16000;
constexpr size_t kMicFrameSamples = 320;  // 20 ms at 16 kHz.
constexpr float kMinimumActiveRms = 300.0f;
constexpr float kNoiseMultiplier = 2.4f;
constexpr float kKeyboardCrestThreshold = 3.0f;
constexpr float kKeyboardRiseMultiplier = 1.55f;
constexpr uint32_t kKeyboardWindowMs = 1100;
constexpr uint8_t kKeyboardHitsRequired = 3;
constexpr uint32_t kKeyboardHoldMs = 1800;
constexpr uint8_t kVoiceFramesRequired = 6;
constexpr uint32_t kVoiceHoldMs = 900;
constexpr uint32_t kSoundWarmupMs = 2000;

// IMU values use g for acceleration and degrees/second for angular velocity.
// Axis-specific posture is intentionally not assumed until the official axis
// diagram and a real StickS3 have been checked.
constexpr uint32_t kImuSampleIntervalMs = 20;
constexpr float kShakeAccelerationG = 2.15f;
constexpr float kShakeGyroDps = 260.0f;
constexpr float kMotionAccelerationDeltaG = 0.16f;
constexpr float kMotionGyroDps = 24.0f;
constexpr uint32_t kShakeCooldownMs = 1800;

constexpr uint32_t kSleepyAfterMs = 30000;
constexpr uint8_t kAwakeBrightness = 160;
constexpr uint8_t kSleepingBrightness = 56;
constexpr uint32_t kDiagnosticsIntervalMs = 2000;
constexpr uint8_t kInvalidFrame = 0xFF;

struct SoundFeatures {
  float rms = 0.0f;
  float peak = 0.0f;
  float crest = 0.0f;
  float zeroCrossingRate = 0.0f;
};

M5Canvas animationCanvas(&M5.Display);
bool canvasReady = false;

MokuState petState = MokuState::Idle;
uint32_t stateStartedAtMs = 0;
uint8_t lastRenderedFrame = kInvalidFrame;

alignas(4) int16_t micSamples[kMicFrameSamples] = {};
bool microphoneReady = false;
bool micCapturePending = false;
float noiseFloorRms = 120.0f;
float previousRms = 0.0f;
uint8_t voiceFrameCount = 0;
uint8_t keyboardHitCount = 0;
uint32_t keyboardWindowStartedAtMs = 0;
uint32_t lastTransientAtMs = 0;
uint32_t listeningUntilMs = 0;
uint32_t workingUntilMs = 0;
SoundFeatures latestSoundFeatures;

bool imuReady = false;
uint32_t lastImuSampleAtMs = 0;
uint32_t shakeCooldownUntilMs = 0;
uint32_t wakeSensorIgnoreUntilMs = 0;

uint32_t bootedAtMs = 0;
uint32_t lastActivityAtMs = 0;
uint32_t lastDiagnosticsAtMs = 0;
bool manualSleepRequested = false;

size_t stateIndex(MokuState state) {
  return static_cast<size_t>(state);
}

const MokuAnimation& animationFor(MokuState state) {
  return kMokuAnimations[stateIndex(state)];
}

bool deadlinePending(uint32_t deadline, uint32_t now) {
  return static_cast<int32_t>(deadline - now) > 0;
}

bool isOneShotReaction(MokuState state) {
  return state == MokuState::Happy || state == MokuState::Angry ||
         state == MokuState::Dizzy || state == MokuState::Sleepy ||
         state == MokuState::Waking;
}

bool isSleepingState(MokuState state) {
  return state == MokuState::Sleepy || state == MokuState::Sleeping;
}

void noteActivity(uint32_t now) {
  lastActivityAtMs = now;
}

void enterState(MokuState nextState, uint32_t now, const char* reason,
                bool restart = false) {
  if (nextState == MokuState::Count || (!restart && nextState == petState)) {
    return;
  }

  const MokuState previousState = petState;
  petState = nextState;
  stateStartedAtMs = now;
  lastRenderedFrame = kInvalidFrame;
  if (nextState != MokuState::Sleepy) {
    manualSleepRequested = false;
  }

  if (nextState == MokuState::Sleeping) {
    M5.Display.setBrightness(kSleepingBrightness);
  } else if (previousState == MokuState::Sleeping || nextState == MokuState::Waking) {
    M5.Display.setBrightness(kAwakeBrightness);
  }

  Serial.printf("Pet state: %s -> %s (%s)\n", animationFor(previousState).name,
                animationFor(nextState).name, reason);
}

bool renderFrame(const MokuFrame& frame) {
  bool drawn = false;
  if (canvasReady) {
    animationCanvas.fillSprite(TFT_BLACK);
    drawn = animationCanvas.drawPng(frame.png, frame.size, 0, 0);
    if (drawn) {
      animationCanvas.pushSprite(0, 0);
    }
  } else {
    M5.Display.startWrite();
    M5.Display.fillScreen(TFT_BLACK);
    drawn = M5.Display.drawPng(frame.png, frame.size, 0, 0);
    M5.Display.endWrite();
  }

  if (!drawn) {
    M5.Display.fillScreen(TFT_RED);
    Serial.println("PNG frame decode failed");
  }
  return drawn;
}

void updateAnimation(uint32_t now) {
  const MokuAnimation& animation = animationFor(petState);
  const uint32_t elapsedMs = now - stateStartedAtMs;
  const uint32_t rawFrame =
      static_cast<uint32_t>((static_cast<uint64_t>(elapsedMs) * animation.fps) / 1000U);

  if (!animation.loop && rawFrame >= animation.frameCount) {
    MokuState nextState = animation.nextState;
    if (petState == MokuState::Sleepy && !manualSleepRequested &&
        now - lastActivityAtMs < kSleepyAfterMs) {
      nextState = MokuState::Waking;
    }
    enterState(nextState, now, "animation complete");
    return;
  }

  const uint8_t frameIndex = animation.loop
                                 ? static_cast<uint8_t>(rawFrame % animation.frameCount)
                                 : static_cast<uint8_t>(rawFrame);
  if (frameIndex == lastRenderedFrame) {
    return;
  }

  lastRenderedFrame = frameIndex;
  renderFrame(animation.frames[frameIndex]);
}

SoundFeatures analyzeSound(const int16_t* samples, size_t count) {
  SoundFeatures result;
  if (count == 0) {
    return result;
  }

  int64_t sum = 0;
  for (size_t index = 0; index < count; ++index) {
    sum += samples[index];
  }
  const int32_t mean = static_cast<int32_t>(sum / static_cast<int64_t>(count));

  uint64_t sumSquares = 0;
  int32_t peak = 0;
  size_t zeroCrossings = 0;
  int32_t previous = static_cast<int32_t>(samples[0]) - mean;
  for (size_t index = 0; index < count; ++index) {
    const int32_t centered = static_cast<int32_t>(samples[index]) - mean;
    const int32_t magnitude = std::abs(centered);
    peak = std::max(peak, magnitude);
    const int64_t centered64 = centered;
    sumSquares += static_cast<uint64_t>(centered64 * centered64);
    if (index != 0 && ((centered >= 0) != (previous >= 0))) {
      ++zeroCrossings;
    }
    previous = centered;
  }

  result.rms = std::sqrt(static_cast<float>(sumSquares) / static_cast<float>(count));
  result.peak = static_cast<float>(peak);
  result.crest = result.peak / std::max(1.0f, result.rms);
  result.zeroCrossingRate =
      static_cast<float>(zeroCrossings) / static_cast<float>(std::max<size_t>(1, count - 1));
  return result;
}

void classifySound(const SoundFeatures& features, uint32_t now) {
  latestSoundFeatures = features;

  if (now - bootedAtMs < kSoundWarmupMs) {
    noiseFloorRms = noiseFloorRms * 0.9f + features.rms * 0.1f;
    previousRms = features.rms;
    return;
  }

  const float activeThreshold =
      std::max(kMinimumActiveRms, noiseFloorRms * kNoiseMultiplier);
  const bool active = features.rms > activeThreshold;

  if (!active || features.rms < noiseFloorRms * 1.7f) {
    noiseFloorRms = noiseFloorRms * 0.985f + features.rms * 0.015f;
  }

  const float risingThreshold =
      std::max(activeThreshold * 1.25f, previousRms * kKeyboardRiseMultiplier);
  const bool transient = active && features.rms > risingThreshold &&
                         features.crest >= kKeyboardCrestThreshold &&
                         features.zeroCrossingRate >= 0.06f;

  if (active) {
    noteActivity(now);
    if (petState == MokuState::Sleeping &&
        !deadlinePending(wakeSensorIgnoreUntilMs, now)) {
      enterState(MokuState::Waking, now, "sound wake");
    }
  }

  if (transient && now - lastTransientAtMs >= 70) {
    lastTransientAtMs = now;
    if (keyboardHitCount == 0 || now - keyboardWindowStartedAtMs > kKeyboardWindowMs) {
      keyboardWindowStartedAtMs = now;
      keyboardHitCount = 0;
    }
    ++keyboardHitCount;
    if (keyboardHitCount >= kKeyboardHitsRequired) {
      workingUntilMs = now + kKeyboardHoldMs;
      keyboardHitCount = 0;
      Serial.println("Audio event: keyboard-like transients");
    }
  } else if (keyboardHitCount != 0 && now - keyboardWindowStartedAtMs > kKeyboardWindowMs) {
    keyboardHitCount = 0;
  }

  const bool voiceLike = active && !transient && now - lastTransientAtMs > 150 &&
                         features.zeroCrossingRate >= 0.015f &&
                         features.zeroCrossingRate <= 0.36f && features.crest < 7.0f;
  if (voiceLike) {
    voiceFrameCount = std::min<uint8_t>(voiceFrameCount + 1, 20);
  } else {
    voiceFrameCount = voiceFrameCount > 1 ? voiceFrameCount - 2 : 0;
  }

  if (voiceFrameCount >= kVoiceFramesRequired) {
    listeningUntilMs = now + kVoiceHoldMs;
  }

  previousRms = features.rms;
}

void queueMicrophoneCapture() {
  if (!microphoneReady || micCapturePending) {
    return;
  }
  micCapturePending = M5.Mic.record(micSamples, kMicFrameSamples, kMicSampleRate, false);
}

void updateMicrophone(uint32_t now) {
  if (!microphoneReady) {
    return;
  }

  if (micCapturePending && M5.Mic.isRecording() == 0) {
    micCapturePending = false;
    classifySound(analyzeSound(micSamples, kMicFrameSamples), now);
  }
  queueMicrophoneCapture();
}

void updateImu(uint32_t now) {
  if (!imuReady || now - lastImuSampleAtMs < kImuSampleIntervalMs) {
    return;
  }
  lastImuSampleAtMs = now;
  M5.Imu.update();

  float ax = 0.0f;
  float ay = 0.0f;
  float az = 0.0f;
  float gx = 0.0f;
  float gy = 0.0f;
  float gz = 0.0f;
  if (!M5.Imu.getAccel(&ax, &ay, &az) || !M5.Imu.getGyro(&gx, &gy, &gz)) {
    return;
  }

  const float acceleration = std::sqrt(ax * ax + ay * ay + az * az);
  const float angularVelocity = std::sqrt(gx * gx + gy * gy + gz * gz);
  const bool strongShake = acceleration >= kShakeAccelerationG ||
                           angularVelocity >= kShakeGyroDps;
  const bool moving = std::fabs(acceleration - 1.0f) >= kMotionAccelerationDeltaG ||
                      angularVelocity >= kMotionGyroDps;

  if (strongShake && !deadlinePending(shakeCooldownUntilMs, now)) {
    shakeCooldownUntilMs = now + kShakeCooldownMs;
    noteActivity(now);
    enterState(MokuState::Angry, now, "strong shake", true);
    Serial.printf("IMU shake: |a|=%.2fg |gyro|=%.1fdps\n", acceleration,
                  angularVelocity);
    return;
  }

  if (moving) {
    noteActivity(now);
    if (isSleepingState(petState) &&
        !deadlinePending(wakeSensorIgnoreUntilMs, now)) {
      enterState(MokuState::Waking, now, "motion wake");
    }
  }
}

void updateButtons(uint32_t now) {
  if (M5.BtnA.wasPressed()) {
    noteActivity(now);
    listeningUntilMs = now + kVoiceHoldMs;
    if (isSleepingState(petState)) {
      enterState(MokuState::Waking, now, "KEY1 wake");
    } else {
      enterState(MokuState::Listening, now, "KEY1 pressed");
    }
  }

  if (M5.BtnA.isPressed()) {
    listeningUntilMs = now + kVoiceHoldMs;
  } else if (M5.BtnA.wasReleased() && petState == MokuState::Listening) {
    enterState(MokuState::Idle, now, "KEY1 released");
  }

  if (M5.BtnB.wasHold()) {
    noteActivity(now);
    manualSleepRequested = true;
    wakeSensorIgnoreUntilMs = now + 1200;
    enterState(MokuState::Sleepy, now, "KEY2 hold", true);
  } else if (M5.BtnB.wasClicked()) {
    noteActivity(now);
    enterState(MokuState::Happy, now, "KEY2 click", true);
  }
}

void updateReactiveState(uint32_t now) {
  if (isOneShotReaction(petState) || petState == MokuState::Sleeping) {
    return;
  }

  if (M5.BtnA.isPressed() || deadlinePending(listeningUntilMs, now)) {
    enterState(MokuState::Listening, now, "voice activity");
    return;
  }

  if (deadlinePending(workingUntilMs, now)) {
    enterState(MokuState::Working, now, "keyboard activity");
    return;
  }

  if (petState == MokuState::Listening || petState == MokuState::Working) {
    enterState(MokuState::Idle, now, "activity ended");
    return;
  }

  if (petState == MokuState::Idle && now - lastActivityAtMs >= kSleepyAfterMs) {
    manualSleepRequested = false;
    enterState(MokuState::Sleepy, now, "inactivity");
  }
}

void logDiagnostics(uint32_t now) {
  if (now - lastDiagnosticsAtMs < kDiagnosticsIntervalMs) {
    return;
  }
  lastDiagnosticsAtMs = now;
  Serial.printf("Audio rms=%.0f noise=%.0f crest=%.2f zcr=%.3f mic=%s imu=%s\n",
                latestSoundFeatures.rms, noiseFloorRms, latestSoundFeatures.crest,
                latestSoundFeatures.zeroCrossingRate,
                microphoneReady ? "ok" : "off", imuReady ? "ok" : "off");
}

void configureDisplay() {
  if (M5.Display.width() > M5.Display.height()) {
    M5.Display.setRotation(M5.Display.getRotation() ^ 1);
  }
  M5.Display.setBrightness(kAwakeBrightness);
  M5.Display.fillScreen(TFT_BLACK);
  Serial.printf("Display ready: %dx%d\n", M5.Display.width(), M5.Display.height());

  animationCanvas.setColorDepth(16);
  canvasReady = animationCanvas.createSprite(M5.Display.width(), M5.Display.height()) != nullptr;
  Serial.printf("Animation canvas: %s\n", canvasReady ? "PSRAM" : "direct LCD fallback");
}

void configureMicrophone() {
  auto micConfig = M5.Mic.config();
  micConfig.sample_rate = kMicSampleRate;
  M5.Mic.config(micConfig);
  microphoneReady = M5.Mic.begin();
  if (microphoneReady) {
    queueMicrophoneCapture();
  }
  Serial.printf("Microphone: %s\n", microphoneReady ? "ready" : "unavailable");
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(100);

  auto config = M5.config();
  config.internal_imu = true;
  config.internal_mic = true;
  config.internal_spk = false;
  M5.begin(config);

  configureDisplay();
  configureMicrophone();
  imuReady = M5.Imu.isEnabled();
  Serial.printf("IMU: %s\n", imuReady ? "ready" : "unavailable");

  bootedAtMs = millis();
  lastActivityAtMs = bootedAtMs;
  stateStartedAtMs = bootedAtMs;
  lastDiagnosticsAtMs = bootedAtMs;
  updateAnimation(bootedAtMs);

  Serial.println("KEY1 hold: LISTENING; KEY2 click: HAPPY; KEY2 hold: sleep");
  Serial.println("Real-device tuning required for microphone and IMU thresholds");
}

void loop() {
  M5.update();
  const uint32_t now = millis();

  updateButtons(now);
  updateImu(now);
  updateMicrophone(now);
  updateReactiveState(now);
  updateAnimation(now);
  logDiagnostics(now);

  delay(1);
}
