#include "chigo96_decoder.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace chigo96 {
namespace {

// Timings are based on the CHIGO96AC / ZH-LT-01 captures and decoder published
// in adafruit/Raw-IR-decoder-for-Arduino PR #3. Ranges are deliberately wider
// than the nominal 6200/7500/475/525/1650 us values to accommodate StickS3's
// onboard demodulator and real remote batteries.
constexpr std::uint32_t kHeaderMarkMinMicros = 4000;
constexpr std::uint32_t kHeaderMarkMaxMicros = 8000;
constexpr std::uint32_t kHeaderSpaceMinMicros = 5500;
constexpr std::uint32_t kHeaderSpaceMaxMicros = 9000;
constexpr std::uint32_t kBitMarkMinMicros = 300;
constexpr std::uint32_t kBitMarkMaxMicros = 900;
constexpr std::uint32_t kZeroSpaceMinMicros = 300;
constexpr std::uint32_t kZeroSpaceMaxMicros = 1100;
constexpr std::uint32_t kOneSpaceMinMicros = 1101;
constexpr std::uint32_t kOneSpaceMaxMicros = 2300;

// Remove narrow pulses of either polarity before looking for the header. This
// repairs a carrier burst split by a short high glitch and a space split by a
// short low glitch. Legitimate CHIGO96 marks/spaces are nominally >= 475 us.
constexpr std::uint32_t kGlitchMicros = 350;
constexpr std::uint32_t kShXhMarkGlitchMicros = 180;
// StickS3 allocates four ESP32-S3 RMT RX blocks: at most 192 symbols / 384
// durations per capture. Keeping the work array to that hardware maximum also
// leaves comfortable stack headroom in Arduino's loop task.
constexpr std::size_t kMaxPulses = 384;

struct Pulse {
  std::uint32_t durationMicros;
  bool mark;
};

bool inRange(std::uint32_t value, std::uint32_t minimum,
             std::uint32_t maximum) {
  return value >= minimum && value <= maximum;
}

std::uint32_t saturatingAdd(std::uint32_t left, std::uint32_t middle,
                            std::uint32_t right) {
  const std::uint64_t sum = static_cast<std::uint64_t>(left) + middle + right;
  return static_cast<std::uint32_t>(
      std::min<std::uint64_t>(sum, std::numeric_limits<std::uint32_t>::max()));
}

void removePulsePair(Pulse* pulses, std::size_t& count, std::size_t index) {
  if (index + 2 < count) {
    std::memmove(&pulses[index], &pulses[index + 2],
                 (count - index - 2) * sizeof(Pulse));
  }
  count -= 2;
}

void coalesceGlitches(Pulse* pulses, std::size_t& count) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t index = 1; index + 1 < count;) {
      if (pulses[index].durationMicros < kGlitchMicros &&
          pulses[index - 1].mark == pulses[index + 1].mark) {
        pulses[index - 1].durationMicros =
            saturatingAdd(pulses[index - 1].durationMicros,
                          pulses[index].durationMicros,
                          pulses[index + 1].durationMicros);
        removePulsePair(pulses, count, index);
        changed = true;
        if (index > 1) {
          --index;
        }
      } else {
        ++index;
      }
    }
  }
}

// StickS3's onboard demodulator can shorten the carrier burst immediately
// following a CHIGO long space. Preserve those short marks for SH/XH decoding,
// while still repairing short spaces that split a real mark and very narrow
// mark noise that splits a real space.
void coalesceShXhGlitches(Pulse* pulses, std::size_t& count) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t index = 1; index + 1 < count;) {
      const bool shortSplitSpace =
          !pulses[index].mark && pulses[index].durationMicros < kGlitchMicros;
      const bool shortSplitMark =
          pulses[index].mark &&
          pulses[index].durationMicros < kShXhMarkGlitchMicros;
      if ((shortSplitSpace || shortSplitMark) &&
          pulses[index - 1].mark == pulses[index + 1].mark) {
        pulses[index - 1].durationMicros =
            saturatingAdd(pulses[index - 1].durationMicros,
                          pulses[index].durationMicros,
                          pulses[index + 1].durationMicros);
        removePulsePair(pulses, count, index);
        changed = true;
        if (index > 1) {
          --index;
        }
      } else {
        ++index;
      }
    }
  }
}

void storeDecodedFrame(const Pulse* pulses, std::size_t count,
                       std::size_t headerIndex,
                       const std::uint8_t bytes[kByteCount], Variant variant,
                       Frame& frame) {
  std::memcpy(frame.bytes, bytes, kByteCount);
  frame.headerMarkMicros = static_cast<std::uint16_t>(
      std::min<std::uint32_t>(pulses[headerIndex].durationMicros, UINT16_MAX));
  frame.headerSpaceMicros = static_cast<std::uint16_t>(std::min<std::uint32_t>(
      pulses[headerIndex + 1].durationMicros, UINT16_MAX));
  frame.cleanedPulseCount = static_cast<std::uint16_t>(
      std::min<std::size_t>(count, UINT16_MAX));
  frame.variant = variant;
  frame.knownZhLtIdentifier = bytes[10] == 0x2A && bytes[11] == 0xD5;
  frame.knownShXhIdentifier = bytes[10] == 0xA5;
}

bool decodeComplementAt(const Pulse* pulses, std::size_t count,
                        std::size_t headerIndex, Frame& frame) {
  constexpr std::size_t kRequiredDataPulses = kBitCount * 2;
  const std::size_t dataStart = headerIndex + 2;
  if (dataStart + kRequiredDataPulses > count) {
    return false;
  }

  std::uint8_t bytes[kByteCount] = {};
  for (std::size_t bitIndex = 0; bitIndex < kBitCount; ++bitIndex) {
    const Pulse& mark = pulses[dataStart + bitIndex * 2];
    const Pulse& space = pulses[dataStart + bitIndex * 2 + 1];
    if (!mark.mark || space.mark ||
        !inRange(mark.durationMicros, kBitMarkMinMicros, kBitMarkMaxMicros)) {
      return false;
    }

    bool one = false;
    if (inRange(space.durationMicros, kZeroSpaceMinMicros,
                kZeroSpaceMaxMicros)) {
      one = false;
    } else if (inRange(space.durationMicros, kOneSpaceMinMicros,
                       kOneSpaceMaxMicros)) {
      one = true;
    } else {
      return false;
    }

    // CHIGO96 sends the least significant bit of each byte first.
    if (one) {
      bytes[bitIndex / 8] |= static_cast<std::uint8_t>(1U << (bitIndex % 8));
    }
  }

  if (!checksumValid(bytes)) {
    return false;
  }

  storeDecodedFrame(pulses, count, headerIndex, bytes,
                    Variant::ComplementPairs, frame);
  return true;
}

bool appendBit(std::uint8_t bytes[kByteCount], std::size_t& bitCount,
               bool one) {
  if (bitCount >= kBitCount) {
    return false;
  }
  if (one) {
    bytes[bitCount / 8] |=
        static_cast<std::uint8_t>(1U << (bitCount % 8));
  }
  ++bitCount;
  return true;
}

bool appendMergedSpace(std::uint32_t durationMicros,
                       std::uint8_t bytes[kByteCount], std::size_t& bitCount) {
  // A normal SH/XH bit uses roughly M500 + S600 for 0 or M500 + S1600
  // for 1. The StickS3 captures show that the mark after a 1 can disappear.
  // Its surrounding spaces then merge into stable durations:
  //   ~2700 = 1,0    ~3800 = 1,1
  //   ~4900 = 1,1,0 ~6000 = 1,1,1
  if (inRange(durationMicros, 300, 1100)) {
    return appendBit(bytes, bitCount, false);
  }
  if (inRange(durationMicros, 1101, 2300)) {
    return appendBit(bytes, bitCount, true);
  }
  if (inRange(durationMicros, 2301, 3400)) {
    return appendBit(bytes, bitCount, true) &&
           appendBit(bytes, bitCount, false);
  }
  if (inRange(durationMicros, 3401, 4500)) {
    return appendBit(bytes, bitCount, true) &&
           appendBit(bytes, bitCount, true);
  }
  if (inRange(durationMicros, 4501, 5600)) {
    return appendBit(bytes, bitCount, true) &&
           appendBit(bytes, bitCount, true) &&
           appendBit(bytes, bitCount, false);
  }
  if (inRange(durationMicros, 5601, 6700)) {
    return appendBit(bytes, bitCount, true) &&
           appendBit(bytes, bitCount, true) &&
           appendBit(bytes, bitCount, true);
  }
  return false;
}

bool decodeShXhAt(const Pulse* pulses, std::size_t count,
                  std::size_t headerIndex, Frame& frame) {
  std::uint8_t bytes[kByteCount] = {};
  std::size_t bitCount = 0;
  for (std::size_t index = headerIndex + 2;
       index + 1 < count && bitCount < kBitCount; index += 2) {
    const Pulse& mark = pulses[index];
    const Pulse& space = pulses[index + 1];
    if (!mark.mark || space.mark ||
        !inRange(mark.durationMicros, 150, 1100)) {
      return false;
    }

    if (space.durationMicros > 6700) {
      // Some captures merge the final one or two data bits into the trailing
      // frame gap. There are at most eight suffixes to try; the A5 identifier
      // and additive checksum select the only valid reconstruction.
      const std::size_t remaining = kBitCount - bitCount;
      if (remaining == 0 || remaining > 3) {
        return false;
      }
      for (std::uint8_t suffix = 0; suffix < (1U << remaining); ++suffix) {
        std::uint8_t candidate[kByteCount] = {};
        std::memcpy(candidate, bytes, sizeof(candidate));
        std::size_t candidateBitCount = bitCount;
        bool appended = true;
        for (std::size_t bit = 0; bit < remaining; ++bit) {
          appended = appended &&
                     appendBit(candidate, candidateBitCount,
                               ((suffix >> bit) & 1U) != 0);
        }
        if (appended && candidate[10] == 0xA5 &&
            additiveChecksumValid(candidate)) {
          storeDecodedFrame(pulses, count, headerIndex, candidate,
                            Variant::ShXhAdditive, frame);
          return true;
        }
      }
      return false;
    }

    if (!appendMergedSpace(space.durationMicros, bytes, bitCount)) {
      return false;
    }
  }

  if (bitCount != kBitCount || !additiveChecksumValid(bytes) ||
      bytes[10] != 0xA5) {
    return false;
  }

  storeDecodedFrame(pulses, count, headerIndex, bytes, Variant::ShXhAdditive,
                    frame);
  return true;
}

bool isHeaderAt(const Pulse* pulses, std::size_t count, std::size_t index) {
  return index + 1 < count && pulses[index].mark && !pulses[index + 1].mark &&
         inRange(pulses[index].durationMicros, kHeaderMarkMinMicros,
                 kHeaderMarkMaxMicros) &&
         inRange(pulses[index + 1].durationMicros, kHeaderSpaceMinMicros,
                 kHeaderSpaceMaxMicros);
}

}  // namespace

bool decode(const volatile std::uint16_t* timingsTicks, std::size_t timingCount,
            std::uint16_t microsPerTick, Frame& frame) {
  frame = {};
  // A clean 96-bit frame has at least 194 mark/space entries. SH/XH captures
  // can be shorter because the onboard demodulator merges adjacent data bits.
  if (timingsTicks == nullptr || microsPerTick == 0 || timingCount < 100) {
    return false;
  }

  // Reuse one work buffer for both variants. Three simultaneous 512-entry
  // buffers would consume too much of the Arduino loop task's stack.
  Pulse pulses[kMaxPulses] = {};
  std::size_t pulseCount = std::min(timingCount, kMaxPulses);
  for (std::size_t index = 0; index < pulseCount; ++index) {
    pulses[index].durationMicros =
        static_cast<std::uint32_t>(timingsTicks[index]) * microsPerTick;
    pulses[index].mark = (index & 1U) == 0;
  }

  std::size_t shXhPulseCount = pulseCount;
  coalesceShXhGlitches(pulses, shXhPulseCount);
  for (std::size_t index = 0; index + 1 < shXhPulseCount; ++index) {
    if (isHeaderAt(pulses, shXhPulseCount, index) &&
        decodeShXhAt(pulses, shXhPulseCount, index, frame)) {
      return true;
    }
  }

  for (std::size_t index = 0; index < pulseCount; ++index) {
    pulses[index].durationMicros =
        static_cast<std::uint32_t>(timingsTicks[index]) * microsPerTick;
    pulses[index].mark = (index & 1U) == 0;
  }
  std::size_t complementPulseCount = pulseCount;
  coalesceGlitches(pulses, complementPulseCount);
  for (std::size_t index = 0; index + 1 < complementPulseCount; ++index) {
    if (isHeaderAt(pulses, complementPulseCount, index) &&
        decodeComplementAt(pulses, complementPulseCount, index, frame)) {
      return true;
    }
  }
  return false;
}

bool checksumValid(const std::uint8_t bytes[kByteCount]) {
  if (bytes == nullptr) {
    return false;
  }
  for (std::size_t index = 0; index < kByteCount; index += 2) {
    if (static_cast<std::uint8_t>(bytes[index] + bytes[index + 1]) != 0xFF) {
      return false;
    }
  }
  return true;
}

bool additiveChecksumValid(const std::uint8_t bytes[kByteCount]) {
  if (bytes == nullptr) {
    return false;
  }
  std::uint8_t sum = 0;
  for (std::size_t index = 0; index + 1 < kByteCount; ++index) {
    sum = static_cast<std::uint8_t>(sum + bytes[index]);
  }
  return sum == bytes[kByteCount - 1];
}

const char* variantName(Variant variant) {
  switch (variant) {
    case Variant::ComplementPairs:
      return "ZH/LT complement-pair";
    case Variant::ShXhAdditive:
      return "SH/XH additive";
    default:
      return "Unknown";
  }
}

const char* checksumName(Variant variant) {
  switch (variant) {
    case Variant::ComplementPairs:
      return "six byte/complement pairs";
    case Variant::ShXhAdditive:
      return "sum(bytes 0..10) == byte 11";
    default:
      return "unknown";
  }
}

const char* timerStatusName(std::uint8_t timerByte) {
  switch (timerByte & 0xA0) {
    case 0x00:
      return "Unused";
    case 0x20:
      return "Off";
    case 0x80:
      return "Set";
    case 0xA0:
      return "Changed";
    default:
      return "Unknown";
  }
}

const char* buttonName(std::uint8_t buttonByte) {
  switch (buttonByte) {
    case 0x00:
      return "POWER";
    case 0x01:
      return "MODE";
    case 0x02:
      return "TEMP UP";
    case 0x03:
      return "TEMP DOWN";
    case 0x04:
      return "VERTICAL SWING";
    case 0x05:
      return "FAN SPEED";
    case 0x06:
      return "TIMER";
    case 0x07:
      return "HORIZONTAL SWING";
    case 0x08:
      return "HOLD";
    case 0x09:
      return "SLEEP";
    case 0x0A:
      return "TURBO";
    case 0x0B:
      return "LAMP";
    default:
      return "UNKNOWN";
  }
}

const char* verticalName(std::uint8_t controlByte) {
  switch (controlByte & 0x0C) {
    case 0x04:
      return "Swing";
    case 0x00:
      return "Wind";
    case 0x08:
      return "Fixed";
    default:
      return "Unknown";
  }
}

const char* horizontalName(std::uint8_t controlByte) {
  return (controlByte & 0x10) ? "Fixed" : "Swing";
}

const char* fanName(std::uint8_t controlByte) {
  switch (controlByte & 0x60) {
    case 0x00:
      return "Auto";
    case 0x20:
      return "3";
    case 0x40:
      return "2";
    case 0x60:
      return "1";
    default:
      return "Unknown";
  }
}

const char* modeName(std::uint8_t modeTemperatureByte) {
  switch (modeTemperatureByte & 0xE0) {
    case 0x00:
      return "Auto";
    case 0x20:
      return "Cool";
    case 0x60:
      return "Fan";
    case 0x40:
      return "Dry";
    case 0x80:
      return "Heat";
    default:
      return "Unknown";
  }
}

std::uint8_t timerHours(std::uint8_t timerByte) {
  return timerByte & 0x1F;
}

std::uint8_t temperatureCelsius(std::uint8_t modeTemperatureByte) {
  return static_cast<std::uint8_t>((modeTemperatureByte & 0x1F) + 16);
}

}  // namespace chigo96
