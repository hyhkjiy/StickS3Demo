#pragma once

#include <cstddef>
#include <cstdint>

namespace chigo96 {

constexpr std::size_t kByteCount = 12;
constexpr std::size_t kBitCount = kByteCount * 8;

enum class Variant : std::uint8_t {
  Unknown,
  ComplementPairs,
  ShXhAdditive,
};

struct Frame {
  std::uint8_t bytes[kByteCount] = {};
  std::uint16_t headerMarkMicros = 0;
  std::uint16_t headerSpaceMicros = 0;
  std::uint16_t cleanedPulseCount = 0;
  Variant variant = Variant::Unknown;
  bool knownZhLtIdentifier = false;
  bool knownShXhIdentifier = false;
};

// Decode an active-low demodulated IR sequence. timingsTicks[0] must be a mark
// and entries must alternate mark/space. CHIGO96 transmits bits LSB-first in
// each byte and protects every command byte with its bitwise complement.
bool decode(const volatile std::uint16_t* timingsTicks, std::size_t timingCount,
            std::uint16_t microsPerTick, Frame& frame);

bool checksumValid(const std::uint8_t bytes[kByteCount]);
bool additiveChecksumValid(const std::uint8_t bytes[kByteCount]);

const char* variantName(Variant variant);
const char* checksumName(Variant variant);

const char* timerStatusName(std::uint8_t timerByte);
const char* buttonName(std::uint8_t buttonByte);
const char* verticalName(std::uint8_t controlByte);
const char* horizontalName(std::uint8_t controlByte);
const char* fanName(std::uint8_t controlByte);
const char* modeName(std::uint8_t modeTemperatureByte);

std::uint8_t timerHours(std::uint8_t timerByte);
std::uint8_t temperatureCelsius(std::uint8_t modeTemperatureByte);

}  // namespace chigo96
