#include <Arduino.h>
#include <M5Unified.h>

#include <IRac.h>
#include <IRrecv.h>
#include <IRremoteESP8266.h>
#include <IRutils.h>

#include <algorithm>
#include <cstdint>

#include "driver/gpio.h"
#include "driver/rmt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#include "chigo96_decoder.h"
#include "ir_learning_wizard.h"

namespace {

// StickS3 board signals. IR_RX must be captured by the ESP32-S3 RMT peripheral.
constexpr gpio_num_t kIrRxPin = GPIO_NUM_42;
constexpr rmt_channel_t kRmtRxChannel = RMT_CHANNEL_4;

// 80 MHz APB / 160 = 2 us per RMT tick, exactly matching IRremoteESP8266's
// internal raw timing unit. Four RX memory blocks give 192 RMT symbols / up to
// 384 mark-space durations on ESP32-S3. Long frames that fill this hardware
// buffer are still reported as raw data with an overflow warning.
constexpr uint8_t kRmtClockDivider = 160;
constexpr uint8_t kRmtMemoryBlocks = 4;
constexpr uint16_t kRmtIdleThresholdTicks = 25000;  // 50 ms at 2 us/tick.
constexpr uint8_t kRmtFilterApbTicks = 80;          // Ignore glitches < 1 us.

// A/C frames are much longer than common TV remote frames. This software
// buffer is deliberately larger than the RMT hardware buffer so decoder state
// and future capture changes cannot overrun it.
constexpr uint16_t kDecodeBufferEntries = 1024;
constexpr uint16_t kMinimumUnknownEntries = 20;
constexpr uint16_t kSoftwareGlitchMicros = 180;
constexpr uint16_t kMinimumPlausibleMarks = 10;
constexpr uint16_t kMinimumLeaderMarkMicros = 700;
constexpr uint32_t kSerialBaud = 115200;
constexpr uint8_t kDisplayBrightness = 150;

RingbufHandle_t rmtRingBuffer = nullptr;
bool receiverReady = false;
bool normalScreenDrawn = false;
uint32_t receivedCount = 0;

// IRremoteESP8266's protocol decoders operate on this library-owned raw buffer.
// We intentionally do not enable its GPIO interrupt receiver: RMT captures the
// signal, then copyRmtCaptureToDecoder() supplies timings to the decoder.
IRrecv irDecoder(static_cast<uint16_t>(kIrRxPin), kDecodeBufferEntries, 50,
                 false);
decode_results decodeResult;

}  // namespace

// IRremoteESP8266 keeps its capture state in this namespace. Declaring the
// existing object lets the RMT adapter feed the library's mature protocol
// decoders without activating its GPIO interrupt based receiver.
namespace _IRrecv {
extern atomic_irparams_t params;
}  // namespace _IRrecv

namespace {

const char* levelName(bool isMark) { return isMark ? "M" : "S"; }

void drawHeader(const char* status, uint16_t color) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.fillRect(0, 0, M5.Display.width(), 22, color);
  M5.Display.setTextColor(TFT_BLACK, color);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 7);
  M5.Display.print("StickS3 IR Receiver");
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(6, 29);
  M5.Display.print(status);
}

void drawWaitingScreen() {
  drawHeader("Waiting for A/C remote...", TFT_CYAN);
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.setCursor(6, 46);
  M5.Display.println("IR_RX: GPIO42 / RMT");
  M5.Display.setCursor(6, 61);
  M5.Display.println("Aim remote at device");
  M5.Display.setCursor(6, 76);
  M5.Display.println("and press any key.");
  M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  M5.Display.setCursor(6, 113);
  M5.Display.println("Details also print to USB serial");
}

void drawErrorScreen(const String& message) {
  drawHeader("Receiver initialization failed", TFT_RED);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(6, 49);
  M5.Display.println(message);
  M5.Display.setCursor(6, 68);
  M5.Display.println("See USB serial log.");
}

void drawWrappedText(const String& text, int32_t x, int32_t& y,
                     int32_t maxWidth, uint16_t color, uint8_t maxLines) {
  M5.Display.setTextColor(color, TFT_BLACK);
  String line;
  uint8_t lines = 0;
  for (size_t index = 0; index < text.length() && lines < maxLines; ++index) {
    const char character = text[index];
    if (character == '\n') {
      M5.Display.setCursor(x, y);
      M5.Display.print(line);
      line = "";
      y += 12;
      ++lines;
      continue;
    }

    const String candidate = line + character;
    if (line.length() && M5.Display.textWidth(candidate) > maxWidth) {
      M5.Display.setCursor(x, y);
      M5.Display.print(line);
      line = String(character);
      y += 12;
      ++lines;
    } else {
      line = candidate;
    }
  }

  if (line.length() && lines < maxLines) {
    M5.Display.setCursor(x, y);
    M5.Display.print(line);
    y += 12;
  }
}

void drawDecodeScreen(const decode_results& result, bool decoded,
                      bool hardwareBufferFull) {
  const String protocol =
      decoded ? typeToString(result.decode_type, result.repeat) : "RAW/UNKNOWN";
  drawHeader("IR signal received", hardwareBufferFull ? TFT_ORANGE : TFT_GREEN);

  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.setCursor(6, 28);
  M5.Display.printf("#%lu  %s", static_cast<unsigned long>(receivedCount),
                    protocol.c_str());

  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(6, 42);
  M5.Display.printf("Bits: %u   Raw: %u%s", result.bits, result.rawlen - 1,
                    hardwareBufferFull ? " FULL" : "");

  int32_t y = 56;
  if (decoded) {
    drawWrappedText("Code: " + resultToHexidecimal(&result), 6, y,
                    M5.Display.width() - 12, TFT_WHITE, 2);
  } else {
    drawWrappedText("Code: --", 6, y, M5.Display.width() - 12, TFT_WHITE, 1);
  }

  const String acDescription = IRAcUtils::resultAcToString(&result);
  if (acDescription.length()) {
    drawWrappedText(acDescription, 6, y, M5.Display.width() - 12, TFT_CYAN, 4);
  } else if (decoded) {
    drawWrappedText("Address/command details are on USB serial.", 6, y,
                    M5.Display.width() - 12, TFT_LIGHTGREY, 2);
  } else {
    drawWrappedText("Protocol not recognized; raw timings printed to serial.",
                    6, y, M5.Display.width() - 12, TFT_LIGHTGREY, 3);
  }
}

void drawChigoScreen(const chigo96::Frame& frame, bool hardwareBufferFull) {
  const uint8_t control = frame.bytes[7];
  const uint8_t modeTemperature = frame.bytes[9];
  drawHeader("CHIGO96AC / SH-XH-01",
             hardwareBufferFull ? TFT_ORANGE : TFT_GREEN);

  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.setCursor(6, 28);
  M5.Display.printf("#%lu CHIGO96AC  %s",
                    static_cast<unsigned long>(receivedCount),
                    frame.variant == chigo96::Variant::ShXhAdditive
                        ? "SH/XH OK"
                        : "pair OK");

  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(6, 42);
  M5.Display.printf("Power:%s  %s  %uC", (control & 0x02) ? "ON" : "OFF",
                    chigo96::modeName(modeTemperature),
                    chigo96::temperatureCelsius(modeTemperature));
  M5.Display.setCursor(6, 55);
  M5.Display.printf("Fan:%s  V:%s  H:%s", chigo96::fanName(control),
                    chigo96::verticalName(control),
                    chigo96::horizontalName(control));
  M5.Display.setTextColor(TFT_CYAN, TFT_BLACK);
  M5.Display.setCursor(6, 68);
  M5.Display.printf("Key: %s", chigo96::buttonName(frame.bytes[5]));
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.setCursor(6, 81);
  M5.Display.printf("Sleep:%s Turbo:%s Lamp:%s",
                    (control & 0x01) ? "ON" : "OFF",
                    (frame.bytes[3] & 0x08) ? "ON" : "OFF",
                    (frame.bytes[3] & 0x01) ? "ON" : "OFF");

  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(6, 96);
  for (size_t index = 0; index < 6; ++index) {
    M5.Display.printf("%02X%s", frame.bytes[index], index == 5 ? "" : " ");
  }
  M5.Display.setCursor(6, 109);
  for (size_t index = 6; index < chigo96::kByteCount; ++index) {
    M5.Display.printf("%02X%s", frame.bytes[index], index == 11 ? "" : " ");
  }
  M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  M5.Display.setCursor(156, 109);
  if (frame.knownShXhIdentifier) {
    M5.Display.print("ID:A5");
  } else if (frame.knownZhLtIdentifier) {
    M5.Display.print("ID:2A D5");
  } else {
    M5.Display.print("ID:variant");
  }
}

void printRawTimings(const decode_results& result) {
  Serial.printf("Raw timings (%u entries, microseconds):\n", result.rawlen - 1);
  for (uint16_t index = 1; index < result.rawlen; ++index) {
    const bool isMark = (index & 1U) != 0;
    Serial.printf("%s%u", levelName(isMark),
                  static_cast<unsigned>(result.rawbuf[index] * kRawTick));
    if (index + 1 < result.rawlen) {
      Serial.print((index % 8U) == 0 ? "\n" : " ");
    }
  }
  Serial.println();
}

void printCapturedRawTimings() {
  const auto& params = _IRrecv::params;
  Serial.printf("Raw timings (%u entries, microseconds):\n", params.rawlen - 1);
  for (uint16_t index = 1; index < params.rawlen; ++index) {
    const bool isMark = (index & 1U) != 0;
    Serial.printf("%s%u", levelName(isMark),
                  static_cast<unsigned>(params.rawbuf[index] * kRawTick));
    if (index + 1 < params.rawlen) {
      Serial.print((index % 8U) == 0 ? "\n" : " ");
    }
  }
  Serial.println();
}

void printChigoFrame(const chigo96::Frame& frame, bool hardwareBufferFull) {
  const uint8_t timer = frame.bytes[1];
  const uint8_t features = frame.bytes[3];
  const uint8_t control = frame.bytes[7];
  const uint8_t modeTemperature = frame.bytes[9];

  Serial.println();
  Serial.println("============================================================");
  Serial.printf("Capture      : #%lu at %lu ms\n",
                static_cast<unsigned long>(receivedCount),
                static_cast<unsigned long>(millis()));
  Serial.printf("IR input     : GPIO%d via ESP32-S3 RMT\n", kIrRxPin);
  Serial.printf("RMT buffer   : %s\n",
                hardwareBufferFull ? "FULL - frame may be truncated" : "OK");
  Serial.println("Protocol     : CHIGO96AC");
  Serial.printf("Variant      : %s\n", chigo96::variantName(frame.variant));
  Serial.printf("Header       : M%u S%u us\n", frame.headerMarkMicros,
                frame.headerSpaceMicros);
  if (frame.variant == chigo96::Variant::ShXhAdditive) {
    Serial.printf("Remote ID    : %02X%s\n", frame.bytes[10],
                  frame.knownShXhIdentifier
                      ? " (SH/XH-01 captured identifier)"
                      : " (unconfirmed SH/XH variant)");
  } else {
    Serial.printf("Remote ID    : %02X %02X%s\n", frame.bytes[10],
                  frame.bytes[11],
                  frame.knownZhLtIdentifier ? " (known ZH/LT family)"
                                             : " (unconfirmed variant)");
  }
  Serial.print("Bytes LSB    : ");
  for (size_t index = 0; index < chigo96::kByteCount; ++index) {
    Serial.printf("%02X%s", frame.bytes[index],
                  index + 1 == chigo96::kByteCount ? "\n" : " ");
  }
  Serial.printf("Checksum     : PASS (%s)\n",
                chigo96::checksumName(frame.variant));
  Serial.printf("Button       : %s (0x%02X)\n",
                chigo96::buttonName(frame.bytes[5]), frame.bytes[5]);
  Serial.printf("Power        : %s\n", (control & 0x02) ? "On" : "Off");
  Serial.printf("Mode         : %s\n", chigo96::modeName(modeTemperature));
  Serial.printf("Temperature  : %u C\n",
                chigo96::temperatureCelsius(modeTemperature));
  Serial.printf("Fan          : %s\n", chigo96::fanName(control));
  Serial.printf("Vertical     : %s\n", chigo96::verticalName(control));
  Serial.printf("Horizontal   : %s\n", chigo96::horizontalName(control));
  Serial.printf("Sleep        : %s\n", (control & 0x01) ? "On" : "Off");
  Serial.printf("Lamp         : %s\n", (features & 0x01) ? "On" : "Off");
  Serial.printf("Hold         : %s\n", (features & 0x04) ? "On" : "Off");
  Serial.printf("Turbo        : %s\n", (features & 0x08) ? "On" : "Off");
  Serial.printf("Timer        : %s, %u hour(s)\n",
                chigo96::timerStatusName(timer), chigo96::timerHours(timer));
  printCapturedRawTimings();
  Serial.println("============================================================");
}

void printDecode(const decode_results& result, bool decoded,
                 bool hardwareBufferFull) {
  Serial.println();
  Serial.println("============================================================");
  Serial.printf("Capture      : #%lu at %lu ms\n",
                static_cast<unsigned long>(receivedCount),
                static_cast<unsigned long>(millis()));
  Serial.printf("IR input     : GPIO%d via ESP32-S3 RMT\n", kIrRxPin);
  Serial.printf("RMT buffer   : %s\n",
                hardwareBufferFull ? "FULL - frame may be truncated" : "OK");

  if (decoded) {
    Serial.print(resultToHumanReadableBasic(&result));
    const String acDescription = IRAcUtils::resultAcToString(&result);
    if (acDescription.length()) {
      Serial.println("A/C fields   : " + acDescription);
    } else {
      Serial.println("A/C fields   : Not available for this protocol/frame");
    }
    Serial.println("Replay source:");
    Serial.println(resultToSourceCode(&result));
  } else {
    Serial.println("Protocol     : UNKNOWN");
    Serial.println("Decode       : No matching decoder; raw timings retained");
  }

  printRawTimings(result);
  Serial.println("============================================================");
}

bool appendTiming(uint16_t durationTicks, bool isMark, uint16_t& rawLength,
                  bool& previousWasMark) {
  if (durationTicks == 0) {
    return true;
  }

  auto& params = _IRrecv::params;
  if (rawLength > 1 && previousWasMark == isMark) {
    const uint32_t combined =
        static_cast<uint32_t>(params.rawbuf[rawLength - 1]) + durationTicks;
    params.rawbuf[rawLength - 1] =
        static_cast<uint16_t>(std::min<uint32_t>(combined, UINT16_MAX));
    return true;
  }

  if (rawLength >= params.bufsize - 1) {
    return false;
  }

  // Decoders expect rawbuf[1] to be a mark, followed by alternating spaces.
  if (rawLength == 1 && !isMark) {
    return true;
  }

  params.rawbuf[rawLength++] = durationTicks;
  previousWasMark = isMark;
  return true;
}

bool copyRmtCaptureToDecoder(const rmt_item32_t* items, size_t itemCount,
                             bool& softwareOverflow) {
  auto& params = _IRrecv::params;
  params.rawlen = 1;
  params.rawbuf[0] = 1;  // Synthetic pre-frame gap used by the decoder API.
  params.overflow = false;

  bool previousWasMark = false;
  uint16_t rawLength = 1;
  for (size_t index = 0; index < itemCount; ++index) {
    const rmt_item32_t& item = items[index];
    if (!appendTiming(item.duration0, item.level0 == 0, rawLength,
                      previousWasMark) ||
        !appendTiming(item.duration1, item.level1 == 0, rawLength,
                      previousWasMark)) {
      softwareOverflow = true;
      break;
    }
  }

  params.rawlen = rawLength;
  params.overflow = softwareOverflow;
  params.rcvstate = kStopState;
  return rawLength > 1;
}

bool filterAndValidateCapture() {
  auto& params = _IRrecv::params;
  if (params.rawlen <= 1) {
    return false;
  }

  // Demodulated IR is active-low, so odd raw entries are carrier bursts
  // (marks). Very short low pulses are typical electrical/ambient glitches,
  // not useful remote data. Remove each glitch and merge the spaces on either
  // side so the remaining mark/space sequence stays valid for the decoders.
  uint16_t writeIndex = 1;
  uint16_t plausibleMarks = 0;
  uint16_t longestMarkMicros = 0;
  for (uint16_t readIndex = 1; readIndex < params.rawlen; readIndex += 2) {
    const uint16_t markTicks = params.rawbuf[readIndex];
    const uint16_t markMicros = markTicks * kRawTick;
    const bool hasFollowingSpace = readIndex + 1 < params.rawlen;
    const uint16_t spaceTicks =
        hasFollowingSpace ? params.rawbuf[readIndex + 1] : 0;

    if (markMicros < kSoftwareGlitchMicros) {
      if (writeIndex > 1) {
        const uint32_t combined =
            static_cast<uint32_t>(params.rawbuf[writeIndex - 1]) + markTicks +
            spaceTicks;
        params.rawbuf[writeIndex - 1] =
            static_cast<uint16_t>(std::min<uint32_t>(combined, UINT16_MAX));
      }
      continue;
    }

    params.rawbuf[writeIndex++] = markTicks;
    ++plausibleMarks;
    longestMarkMicros = std::max(longestMarkMicros, markMicros);
    if (hasFollowingSpace) {
      params.rawbuf[writeIndex++] = spaceTicks;
    }
  }

  params.rawlen = writeIndex;
  if (writeIndex < params.bufsize) {
    params.rawbuf[writeIndex] = 0;
  }

  // Consumer IR frames contain a repeated pulse train and normally include a
  // leader or another long mark. Requiring both properties rejects isolated
  // ambient spikes without relying on the UNKNOWN hash decoder.
  return plausibleMarks >= kMinimumPlausibleMarks &&
         longestMarkMicros >= kMinimumLeaderMarkMicros;
}

bool startRmtReceiver() {
  if (rmtRingBuffer == nullptr) {
    return false;
  }
  const esp_err_t error = rmt_rx_start(kRmtRxChannel, true);
  if (error != ESP_OK) {
    Serial.printf("RMT: failed to start receiver: %s\n", esp_err_to_name(error));
    return false;
  }
  return true;
}

bool initializeRmtReceiver() {
  rmt_config_t config = {};
  config.rmt_mode = RMT_MODE_RX;
  config.channel = kRmtRxChannel;
  config.gpio_num = kIrRxPin;
  config.clk_div = kRmtClockDivider;
  config.mem_block_num = kRmtMemoryBlocks;
  config.flags = 0;
  config.rx_config.filter_en = true;
  config.rx_config.filter_ticks_thresh = kRmtFilterApbTicks;
  config.rx_config.idle_threshold = kRmtIdleThresholdTicks;

  gpio_pullup_en(kIrRxPin);
  esp_err_t error = rmt_config(&config);
  if (error != ESP_OK) {
    Serial.printf("RMT: configuration failed: %s\n", esp_err_to_name(error));
    return false;
  }

  error = rmt_driver_install(kRmtRxChannel, 4096, 0);
  if (error != ESP_OK) {
    Serial.printf("RMT: driver install failed: %s\n", esp_err_to_name(error));
    return false;
  }

  error = rmt_get_ringbuf_handle(kRmtRxChannel, &rmtRingBuffer);
  if (error != ESP_OK || rmtRingBuffer == nullptr) {
    Serial.printf("RMT: ring buffer unavailable: %s\n", esp_err_to_name(error));
    return false;
  }
  return startRmtReceiver();
}

void pollRmtReceiver() {
  size_t receivedBytes = 0;
  auto* items = static_cast<rmt_item32_t*>(
      xRingbufferReceive(rmtRingBuffer, &receivedBytes, 0));
  if (items == nullptr) {
    return;
  }

  rmt_rx_stop(kRmtRxChannel);
  const size_t itemCount = receivedBytes / sizeof(rmt_item32_t);
  const size_t hardwareCapacity =
      static_cast<size_t>(kRmtMemoryBlocks) * RMT_MEM_ITEM_NUM;
  bool hardwareBufferFull = itemCount >= hardwareCapacity - 1;
  bool softwareOverflow = false;
  const bool captured =
      copyRmtCaptureToDecoder(items, itemCount, softwareOverflow);
  vRingbufferReturnItem(rmtRingBuffer, items);

  chigo96::Frame chigoFrame;
  const bool chigoDecoded =
      captured && chigo96::decode(_IRrecv::params.rawbuf + 1,
                                  _IRrecv::params.rawlen - 1, kRawTick,
                                  chigoFrame);
  if (!irlearn::normalMode()) {
    if (chigoDecoded) {
      hardwareBufferFull = hardwareBufferFull || softwareOverflow;
      if (irlearn::handleFrame(chigoFrame, hardwareBufferFull)) {
        Serial.printf("LEARN_RAW,%s\n", irlearn::currentAction());
        printCapturedRawTimings();
      }
    } else if (captured && irlearn::waitingForFrame()) {
      irlearn::noteRejectedCapture();
    }
  } else if (chigoDecoded) {
    ++receivedCount;
    hardwareBufferFull = hardwareBufferFull || softwareOverflow;
    printChigoFrame(chigoFrame, hardwareBufferFull);
    drawChigoScreen(chigoFrame, hardwareBufferFull);
  } else if (captured && !hardwareBufferFull && !softwareOverflow &&
             filterAndValidateCapture()) {
    ++receivedCount;
    const bool libraryMatched = irDecoder.decode(&decodeResult);
    const bool decoded =
        libraryMatched && decodeResult.decode_type != decode_type_t::UNKNOWN;
    hardwareBufferFull = hardwareBufferFull || softwareOverflow;
    printDecode(decodeResult, decoded, hardwareBufferFull);
    drawDecodeScreen(decodeResult, decoded, hardwareBufferFull);
  }

  if (!startRmtReceiver()) {
    receiverReady = false;
    drawErrorScreen("Could not restart RMT");
  }
}

}  // namespace

void setup() {
  Serial.begin(kSerialBaud);
  delay(100);
  Serial.println();
  Serial.println("StickS3 A/C infrared receiver starting...");

  auto config = M5.config();
  config.internal_spk = false;
  config.internal_mic = false;
  config.output_power = false;
  M5.begin(config);

  M5.Display.setRotation(1);
  M5.Display.setBrightness(kDisplayBrightness);
  M5.Display.setTextSize(1);
  M5.Display.setTextWrap(false);

  // IR_RX is powered from StickS3's controlled EXT_5V network. Receiving IR
  // therefore needs output mode. While this firmware is running, power the
  // device only from USB-C or Hat2-Bus 5V_IN; never feed 5 V into Grove 5V or
  // Hat EXT_5V. The onboard IR receiver is the only intended external-network
  // load here, so its expected current is small (well below the 0.38 A port
  // ceiling). Speaker initialization is disabled above and end() keeps the
  // AW8737 amplifier off because IR reception and the amplifier are mutually
  // exclusive on StickS3.
  M5.Speaker.end();
  M5.Power.setExtOutput(true);

#if DECODE_HASH
  irDecoder.setUnknownThreshold(kMinimumUnknownEntries);
#endif
  irDecoder.setTolerance(kTolerance);

  receiverReady = initializeRmtReceiver();
  if (receiverReady) {
    Serial.printf("Ready: IR_RX GPIO%d, RMT channel %d, %u us frame gap.\n",
                  kIrRxPin, kRmtRxChannel,
                  kRmtIdleThresholdTicks * kRmtClockDivider / 80);
    Serial.println("Speaker amplifier: OFF");
    Serial.println("EXT_5V output: ON (USB-C or Hat 5V_IN power only)");
    Serial.printf("Noise gate: <%u us glitches removed, >=%u marks and >=%u us leader required.\n",
                  kSoftwareGlitchMicros, kMinimumPlausibleMarks,
                  kMinimumLeaderMarkMicros);
    Serial.println("Custom decoder: CHIGO96AC ZH/LT + SH/XH variants, checksum required");
    irlearn::begin();
  } else {
    drawErrorScreen("RMT setup failed");
  }
}

void loop() {
  M5.update();
  if (receiverReady) {
    irlearn::update();
    if (irlearn::normalMode() && !normalScreenDrawn) {
      normalScreenDrawn = true;
      Serial.println("Mode: normal IR receiver");
      drawWaitingScreen();
    }
    pollRmtReceiver();
  }
  delay(1);
}
