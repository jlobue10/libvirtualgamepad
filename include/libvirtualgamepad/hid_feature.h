#pragma once

#include <cstddef>
#include <cstdint>

namespace lvg {

template <std::size_t N>
[[nodiscard]] constexpr std::size_t calc_max_feature_report_bytes(const std::uint8_t (&desc)[N]) noexcept {
  std::size_t report_size_bits = 0;
  std::size_t report_count = 0;
  std::uint8_t current_id = 0;
  bool has_report_id = false;

  std::size_t feature_bits_by_id[256] {};

  std::size_t i = 0;
  while (i < N) {
    const std::uint8_t prefix = desc[i];

    if (prefix == 0xFE) {
      if (i + 1 >= N) break;
      const std::size_t data_len = desc[i + 1];
      i += 3 + data_len;
      continue;
    }

    // Short item size: 0/1/2 -> 0/1/2 bytes; 3 -> 4 bytes
    const std::size_t size_code = prefix & 0x03;
    const std::size_t data_len = (size_code == 3) ? 4 : size_code;
    const std::uint8_t tag_and_type = prefix & 0xFC;

    if (i + 1 + data_len > N) break;

    std::uint32_t value = 0;
    for (std::size_t b = 0; b < data_len; ++b) {
      value |= static_cast<std::uint32_t>(desc[i + 1 + b]) << (8 * b);
    }

    switch (tag_and_type) {
      case 0x74: // Report Size (Global, tag 0111, type 01 -> 0x74)
        report_size_bits = value;
        break;
      case 0x94: // Report Count (Global, tag 1001, type 01 -> 0x94)
        report_count = value;
        break;
      case 0x84: // Report ID (Global, tag 1000, type 01 -> 0x84)
        current_id = static_cast<std::uint8_t>(value & 0xFF);
        has_report_id = true;
        break;
      case 0xB0: // Feature (Main, tag 1011, type 00 -> 0xB0)
        feature_bits_by_id[current_id] += report_size_bits * report_count;
        break;
      default:
        break;
    }

    i += 1 + data_len;
  }

  std::size_t max_bytes = 0;
  for (std::size_t id = 0; id < 256; ++id) {
    if (feature_bits_by_id[id] > 0) {
      const std::size_t total_bits = feature_bits_by_id[id] + (has_report_id ? 8 : 0);
      const std::size_t bytes = (total_bits + 7) / 8;
      if (bytes > max_bytes) {
        max_bytes = bytes;
      }
    }
  }

  return max_bytes;
}

} // namespace lvg