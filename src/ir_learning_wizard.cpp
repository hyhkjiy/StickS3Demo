#include "ir_learning_wizard.h"

#include <Arduino.h>
#include <M5Unified.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace irlearn {
namespace {

constexpr std::uint32_t kReleaseGuardMs = 1000;
constexpr std::uint8_t kMaxRecords = 40;

enum class State : std::uint8_t {
  Menu,
  Setup,
  Capturing,
  ReleaseGuard,
  Complete,
  Normal,
};

struct Step {
  const char* label;
  std::uint8_t action;
};

enum Action : std::uint8_t {
  TempUp,
  TempDown,
  Mode,
  Fan,
  VerticalSwing,
  HorizontalSwing,
  Power,
  Sleep,
  Turbo,
  Lamp,
  Hold,
  Timer,
  ActionCount,
};

constexpr const char* kActionNames[ActionCount] = {
    "TEMP+", "TEMP-", "MODE", "FAN",   "V-SWING", "H-SWING",
    "POWER", "SLEEP", "TURBO", "LAMP", "HOLD",    "TIMER",
};

// Paired toggles return the remote to its starting state. Repeated temperature,
// mode, and fan actions provide enough samples to distinguish state fields,
// button fields, and the rolling checksum in a single guided session.
constexpr Step kSteps[] = {
    {"TEMP+  1/3", TempUp}, {"TEMP+  2/3", TempUp},
    {"TEMP+  3/3", TempUp}, {"TEMP-  1/3", TempDown},
    {"TEMP-  2/3", TempDown}, {"TEMP-  3/3", TempDown},
    {"MODE   1/6", Mode}, {"MODE   2/6", Mode},
    {"MODE   3/6", Mode}, {"MODE   4/6", Mode},
    {"MODE   5/6", Mode}, {"MODE   6/6", Mode},
    {"FAN    1/5", Fan}, {"FAN    2/5", Fan},
    {"FAN    3/5", Fan}, {"FAN    4/5", Fan},
    {"FAN    5/5", Fan},
    {"V-SWING 1/2", VerticalSwing}, {"V-SWING 2/2", VerticalSwing},
    {"H-SWING 1/2", HorizontalSwing},
    {"H-SWING 2/2", HorizontalSwing},
    {"POWER  1/2", Power}, {"POWER  2/2", Power},
    {"SLEEP  1/2", Sleep}, {"SLEEP  2/2", Sleep},
    {"TURBO  1/2", Turbo}, {"TURBO  2/2", Turbo},
    {"LAMP   1/2", Lamp}, {"LAMP   2/2", Lamp},
    {"HOLD   1/2", Hold}, {"HOLD   2/2", Hold},
    {"TIMER  1/3", Timer}, {"TIMER  2/3", Timer},
    {"TIMER  3/3", Timer},
};

constexpr std::size_t kStepCount = sizeof(kSteps) / sizeof(kSteps[0]);
static_assert(kStepCount <= kMaxRecords, "learning record buffer too small");

struct Record {
  std::uint8_t stepIndex = 0;
  std::uint8_t bytes[chigo96::kByteCount] = {};
  std::uint16_t headerMarkMicros = 0;
  std::uint16_t headerSpaceMicros = 0;
};

State state = State::Menu;
std::size_t stepIndex = 0;
std::uint8_t recordCount = 0;
std::uint16_t rejectedForStep = 0;
std::uint32_t releaseUntilMs = 0;
Record records[kMaxRecords] = {};
std::uint8_t learnedButtonCodes[ActionCount] = {};

void header(const char* title, std::uint16_t color) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.fillRect(0, 0, M5.Display.width(), 22, color);
  M5.Display.setTextColor(TFT_BLACK, color);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 7);
  M5.Display.print(title);
}

void line(std::int32_t y, const char* text, std::uint16_t color = TFT_WHITE) {
  M5.Display.setTextColor(color, TFT_BLACK);
  M5.Display.setCursor(6, y);
  M5.Display.print(text);
}

void drawMenu() {
  header("SH/XH IR Protocol Lab", TFT_CYAN);
  line(34, "Guided, checksum-verified capture");
  line(54, "KEY1  Start learning wizard", TFT_YELLOW);
  line(72, "KEY2  Normal IR receiver", TFT_GREEN);
  line(98, "Remote distance: 30-80 cm", TFT_LIGHTGREY);
  line(113, "Aim directly at IR_RX", TFT_LIGHTGREY);
}

void drawSetup() {
  header("Learning setup", TFT_ORANGE);
  line(29, "Set remote before capture:", TFT_YELLOW);
  line(44, "ON / COOL / 24C / FAN AUTO");
  line(59, "Swing fixed; options OFF");
  line(78, "KEY1  Ready - begin", TFT_GREEN);
  line(94, "KEY2  Normal receiver", TFT_LIGHTGREY);
  line(111, "Unavailable keys can be skipped later");
}

void drawStep(const char* status = nullptr, std::uint16_t statusColor = TFT_CYAN) {
  header("Guided IR learning", TFT_BLUE);
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.setCursor(6, 29);
  M5.Display.printf("Step %u/%u", static_cast<unsigned>(stepIndex + 1),
                    static_cast<unsigned>(kStepCount));
  line(47, "Press remote button:", TFT_WHITE);
  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(6, 62);
  M5.Display.print(kSteps[stepIndex].label);
  M5.Display.setTextSize(1);
  if (status != nullptr) {
    line(89, status, statusColor);
  } else {
    line(89, "Waiting for checksum-valid frame...", TFT_CYAN);
  }
  line(106, "KEY2 skip | hold KEY2 finish", TFT_DARKGREY);
  if (rejectedForStep >= 3) {
    line(119, "Retry at 30-80cm, aim straight", TFT_ORANGE);
  }
}

void drawReleaseGuard(const Record& record) {
  header("Frame accepted", TFT_GREEN);
  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.setCursor(6, 31);
  M5.Display.printf("%s  checksum OK", kSteps[record.stepIndex].label);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(6, 50);
  M5.Display.printf("Button:%02X  Temp:%uC  Mode:%s", record.bytes[5],
                    chigo96::temperatureCelsius(record.bytes[9]),
                    chigo96::modeName(record.bytes[9]));
  M5.Display.setCursor(6, 68);
  for (std::size_t index = 0; index < 6; ++index) {
    M5.Display.printf("%02X%s", record.bytes[index], index == 5 ? "" : " ");
  }
  M5.Display.setCursor(6, 82);
  for (std::size_t index = 6; index < chigo96::kByteCount; ++index) {
    M5.Display.printf("%02X%s", record.bytes[index], index == 11 ? "" : " ");
  }
  line(104, "Release remote; next prompt soon", TFT_LIGHTGREY);
}

void printBytes(const std::uint8_t bytes[chigo96::kByteCount]) {
  for (std::size_t index = 0; index < chigo96::kByteCount; ++index) {
    Serial.printf("%02X%s", bytes[index],
                  index + 1 == chigo96::kByteCount ? "" : " ");
  }
}

void printDiff(const Record* previous, const Record& current) {
  Serial.printf("LEARN_DIFF,%u,%s,", static_cast<unsigned>(current.stepIndex + 1),
                kSteps[current.stepIndex].label);
  if (previous == nullptr) {
    Serial.println("FIRST_FRAME");
    return;
  }
  bool changed = false;
  for (std::size_t index = 0; index < chigo96::kByteCount; ++index) {
    if (previous->bytes[index] != current.bytes[index]) {
      Serial.printf("B%u:%02X>%02X;", static_cast<unsigned>(index),
                    previous->bytes[index], current.bytes[index]);
      changed = true;
    }
  }
  if (!changed) {
    Serial.print("NO_BYTE_CHANGE");
  }
  Serial.println();
}

void printRecord(const Record& record) {
  Serial.printf("LEARN_RECORD,%u,%s,button=%02X,temp=%u,mode=%s,header=%u/%u,bytes=",
                static_cast<unsigned>(record.stepIndex + 1),
                kSteps[record.stepIndex].label, record.bytes[5],
                chigo96::temperatureCelsius(record.bytes[9]),
                chigo96::modeName(record.bytes[9]), record.headerMarkMicros,
                record.headerSpaceMicros);
  printBytes(record.bytes);
  Serial.println();
}

void printSummary() {
  Serial.println();
  Serial.println("===== SHXH_LEARN_DATASET_BEGIN =====");
  Serial.println("FORMAT: index,action,button,temp,mode,header,bytes");
  std::uint32_t headerMarkSum = 0;
  std::uint32_t headerSpaceSum = 0;
  for (std::uint8_t index = 0; index < recordCount; ++index) {
    printRecord(records[index]);
    printDiff(index == 0 ? nullptr : &records[index - 1], records[index]);
    headerMarkSum += records[index].headerMarkMicros;
    headerSpaceSum += records[index].headerSpaceMicros;
  }
  if (recordCount != 0) {
    Serial.printf("LEARN_FINGERPRINT,frames=%u,header_avg=%lu/%lu,id=A5,checksum=sum_B0_B10\n",
                  recordCount,
                  static_cast<unsigned long>(headerMarkSum / recordCount),
                  static_cast<unsigned long>(headerSpaceSum / recordCount));
  }
  for (std::uint8_t action = 0; action < ActionCount; ++action) {
    if (learnedButtonCodes[action] != 0xFF) {
      Serial.printf("LEARN_BUTTON_MAP,%s,0x%02X\n", kActionNames[action],
                    learnedButtonCodes[action]);
    }
  }
  Serial.println("===== SHXH_LEARN_DATASET_END =====");
}

void finish() {
  state = State::Complete;
  printSummary();
  header("Learning complete", TFT_GREEN);
  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.setCursor(6, 34);
  M5.Display.printf("%u verified frames captured", recordCount);
  line(54, "Dataset + byte diffs on serial");
  line(76, "KEY1  Run another session", TFT_CYAN);
  line(94, "KEY2  Normal receiver", TFT_LIGHTGREY);
}

void startSession() {
  std::memset(records, 0, sizeof(records));
  std::memset(learnedButtonCodes, 0xFF, sizeof(learnedButtonCodes));
  recordCount = 0;
  stepIndex = 0;
  rejectedForStep = 0;
  state = State::Capturing;
  Serial.println();
  Serial.println("===== SHXH_LEARN_SESSION_START =====");
  Serial.println("Baseline requested: ON, COOL, 24C, FAN AUTO, swing fixed, options OFF");
  drawStep();
}

void skipStep() {
  Serial.printf("LEARN_SKIP,%u,%s\n", static_cast<unsigned>(stepIndex + 1),
                kSteps[stepIndex].label);
  ++stepIndex;
  rejectedForStep = 0;
  if (stepIndex >= kStepCount) {
    finish();
  } else {
    drawStep("Skipped; press next remote key", TFT_ORANGE);
  }
}

}  // namespace

void begin() {
  state = State::Menu;
  drawMenu();
}

void update() {
  const std::uint32_t now = millis();
  switch (state) {
    case State::Menu:
      if (M5.BtnA.wasClicked()) {
        state = State::Setup;
        drawSetup();
      } else if (M5.BtnB.wasClicked()) {
        state = State::Normal;
      }
      break;
    case State::Setup:
      if (M5.BtnA.wasClicked()) {
        startSession();
      } else if (M5.BtnB.wasClicked()) {
        state = State::Normal;
      }
      break;
    case State::Capturing:
      if (M5.BtnB.wasHold()) {
        finish();
      } else if (M5.BtnB.wasClicked()) {
        skipStep();
      }
      break;
    case State::ReleaseGuard:
      if (static_cast<std::int32_t>(now - releaseUntilMs) >= 0) {
        ++stepIndex;
        rejectedForStep = 0;
        if (stepIndex >= kStepCount) {
          finish();
        } else {
          state = State::Capturing;
          drawStep();
        }
      }
      break;
    case State::Complete:
      if (M5.BtnA.wasClicked()) {
        state = State::Setup;
        drawSetup();
      } else if (M5.BtnB.wasClicked()) {
        state = State::Normal;
      }
      break;
    case State::Normal:
      break;
  }
}

bool normalMode() { return state == State::Normal; }

bool waitingForFrame() { return state == State::Capturing; }

bool handleFrame(const chigo96::Frame& frame, bool hardwareBufferFull) {
  if (!waitingForFrame()) {
    return false;
  }
  if (hardwareBufferFull || frame.variant != chigo96::Variant::ShXhAdditive ||
      !frame.knownShXhIdentifier) {
    noteRejectedCapture();
    return false;
  }

  const Step& step = kSteps[stepIndex];
  const std::uint8_t learnedCode = learnedButtonCodes[step.action];
  if (learnedCode != 0xFF && frame.bytes[5] != learnedCode) {
    ++rejectedForStep;
    char message[64] = {};
    std::snprintf(message, sizeof(message), "Wrong key %02X; expected %02X",
                  frame.bytes[5], learnedCode);
    drawStep(message, TFT_ORANGE);
    Serial.printf("LEARN_WRONG_KEY,%u,action=%s,expected=%02X,actual=%02X\n",
                  static_cast<unsigned>(stepIndex + 1),
                  kActionNames[step.action], learnedCode, frame.bytes[5]);
    return false;
  }
  learnedButtonCodes[step.action] = frame.bytes[5];

  Record& record = records[recordCount++];
  record.stepIndex = static_cast<std::uint8_t>(stepIndex);
  std::memcpy(record.bytes, frame.bytes, sizeof(record.bytes));
  record.headerMarkMicros = frame.headerMarkMicros;
  record.headerSpaceMicros = frame.headerSpaceMicros;
  printRecord(record);
  printDiff(recordCount < 2 ? nullptr : &records[recordCount - 2], record);

  releaseUntilMs = millis() + kReleaseGuardMs;
  state = State::ReleaseGuard;
  drawReleaseGuard(record);
  return true;
}

void noteRejectedCapture() {
  if (!waitingForFrame()) {
    return;
  }
  rejectedForStep = std::min<std::uint16_t>(rejectedForStep + 1, UINT16_MAX);
  if (rejectedForStep == 1 || rejectedForStep == 3 ||
      (rejectedForStep % 5) == 0) {
    char message[64] = {};
    std::snprintf(message, sizeof(message), "Bad/incomplete frame x%u - retry",
                  rejectedForStep);
    drawStep(message, TFT_ORANGE);
  }
}

const char* currentAction() {
  return stepIndex < kStepCount ? kSteps[stepIndex].label : "DONE";
}

}  // namespace irlearn
