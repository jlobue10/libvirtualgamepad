// Copyright (c) 2026 Chase Payne
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include "hid_feature.h"

// The USB device contract shared by our UHID and VHF implementations. Report
// IDs, usage pages, usages and lengths identify the transport to native hosts;
// they are not interchangeable padding even when the byte counts match.
namespace lvg::ds4_usb {
inline constexpr std::uint8_t report_descriptor[] = {
  0x05, 0x01,        // Usage Page (Generic Desktop Ctrls)
  0x09, 0x05,        // Usage (Game Pad)
  0xa1, 0x01,        // Collection (Application)
  0x85, 0x01,        //   Report ID (1)
  0x09, 0x30,        //   Usage (X)
  0x09, 0x31,        //   Usage (Y)
  0x09, 0x32,        //   Usage (Z)
  0x09, 0x35,        //   Usage (Rz)
  0x15, 0x00,        //   Logical Minimum (0)
  0x26, 0xff, 0x00,  //   Logical Maximum (255)
  0x75, 0x08,        //   Report Size (8)
  0x95, 0x04,        //   Report Count (4)
  0x81, 0x02,        //   Input (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position)
  0x09, 0x39,        //   Usage (Hat switch)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x07,        //   Logical Maximum (7)
  0x35, 0x00,        //   Physical Minimum (0)
  0x46, 0x3b, 0x01,  //   Physical Maximum (315)
  0x65, 0x14,        //   Unit (System: English Rotation, Length: Centimeter)
  0x75, 0x04,        //   Report Size (4)
  0x95, 0x01,        //   Report Count (1)
  0x81, 0x42,        //   Input (Data,Var,Abs,No Wrap,Linear,Preferred State,Null State)
  0x65, 0x00,        //   Unit (None)
  0x05, 0x09,        //   Usage Page (Button)
  0x19, 0x01,        //   Usage Minimum (0x01)
  0x29, 0x0e,        //   Usage Maximum (0x0E)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x01,        //   Logical Maximum (1)
  0x75, 0x01,        //   Report Size (1)
  0x95, 0x0e,        //   Report Count (14)
  0x81, 0x02,        //   Input (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position)
  0x06, 0x00, 0xff,  //   Usage Page (Vendor Defined 0xFF00)
  0x09, 0x20,        //   Usage (0x20)
  0x75, 0x06,        //   Report Size (6)
  0x95, 0x01,        //   Report Count (1)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x3f,        //   Logical Maximum (63)
  0x81, 0x02,        //   Input (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position)
  0x05, 0x01,        //   Usage Page (Generic Desktop Ctrls)
  0x09, 0x33,        //   Usage (Rx)
  0x09, 0x34,        //   Usage (Ry)
  0x15, 0x00,        //   Logical Minimum (0)
  0x26, 0xff, 0x00,  //   Logical Maximum (255)
  0x75, 0x08,        //   Report Size (8)
  0x95, 0x02,        //   Report Count (2)
  0x81, 0x02,        //   Input (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position)
  0x06, 0x00, 0xff,  //   Usage Page (Vendor Defined 0xFF00)
  0x09, 0x21,        //   Usage (0x21)
  0x95, 0x36,        //   Report Count (54)
  0x81, 0x02,        //   Input (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position)
  0x85, 0x05,        //   Report ID (5)
  0x09, 0x22,        //   Usage (0x22)
  0x95, 0x1f,        //   Report Count (31)
  0x91, 0x02,        //   Output (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x04,        //   Report ID (4)
  0x09, 0x23,        //   Usage (0x23)
  0x95, 0x24,        //   Report Count (36)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x02,        //   Report ID (2)
  0x09, 0x24,        //   Usage (0x24)
  0x95, 0x24,        //   Report Count (36)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x08,        //   Report ID (8)
  0x09, 0x25,        //   Usage (0x25)
  0x95, 0x03,        //   Report Count (3)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x10,        //   Report ID (16)
  0x09, 0x26,        //   Usage (0x26)
  0x95, 0x04,        //   Report Count (4)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x11,        //   Report ID (17)
  0x09, 0x27,        //   Usage (0x27)
  0x95, 0x02,        //   Report Count (2)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x12,        //   Report ID (18)
  0x06, 0x02, 0xff,  //   Usage Page (Vendor Defined 0xFF02)
  0x09, 0x21,        //   Usage (0x21)
  0x95, 0x0f,        //   Report Count (15)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x13,        //   Report ID (19)
  0x09, 0x22,        //   Usage (0x22)
  0x95, 0x16,        //   Report Count (22)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x14,        //   Report ID (20)
  0x06, 0x05, 0xff,  //   Usage Page (Vendor Defined 0xFF05)
  0x09, 0x20,        //   Usage (0x20)
  0x95, 0x10,        //   Report Count (16)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x15,        //   Report ID (21)
  0x09, 0x21,        //   Usage (0x21)
  0x95, 0x2c,        //   Report Count (44)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x06, 0x80, 0xff,  //   Usage Page (Vendor Defined 0xFF80)
  0x85, 0x80,        //   Report ID (-128)
  0x09, 0x20,        //   Usage (0x20)
  0x95, 0x06,        //   Report Count (6)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x81,        //   Report ID (-127)
  0x09, 0x21,        //   Usage (0x21)
  0x95, 0x06,        //   Report Count (6)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x82,        //   Report ID (-126)
  0x09, 0x22,        //   Usage (0x22)
  0x95, 0x05,        //   Report Count (5)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x83,        //   Report ID (-125)
  0x09, 0x23,        //   Usage (0x23)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x84,        //   Report ID (-124)
  0x09, 0x24,        //   Usage (0x24)
  0x95, 0x04,        //   Report Count (4)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x85,        //   Report ID (-123)
  0x09, 0x25,        //   Usage (0x25)
  0x95, 0x06,        //   Report Count (6)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x86,        //   Report ID (-122)
  0x09, 0x26,        //   Usage (0x26)
  0x95, 0x06,        //   Report Count (6)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x87,        //   Report ID (-121)
  0x09, 0x27,        //   Usage (0x27)
  0x95, 0x23,        //   Report Count (35)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x88,        //   Report ID (-120)
  0x09, 0x28,        //   Usage (0x28)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x89,        //   Report ID (-119)
  0x09, 0x29,        //   Usage (0x29)
  0x95, 0x02,        //   Report Count (2)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x90,        //   Report ID (-112)
  0x09, 0x30,        //   Usage (0x30)
  0x95, 0x05,        //   Report Count (5)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x91,        //   Report ID (-111)
  0x09, 0x31,        //   Usage (0x31)
  0x95, 0x03,        //   Report Count (3)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x92,        //   Report ID (-110)
  0x09, 0x32,        //   Usage (0x32)
  0x95, 0x03,        //   Report Count (3)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x93,        //   Report ID (-109)
  0x09, 0x33,        //   Usage (0x33)
  0x95, 0x0c,        //   Report Count (12)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0x94,        //   Report ID (-108)
  0x09, 0x34,        //   Usage (0x34)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa0,        //   Report ID (-96)
  0x09, 0x40,        //   Usage (0x40)
  0x95, 0x06,        //   Report Count (6)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa1,        //   Report ID (-95)
  0x09, 0x41,        //   Usage (0x41)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa2,        //   Report ID (-94)
  0x09, 0x42,        //   Usage (0x42)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa3,        //   Report ID (-93)
  0x09, 0x43,        //   Usage (0x43)
  0x95, 0x30,        //   Report Count (48)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa4,        //   Report ID (-92)
  0x09, 0x44,        //   Usage (0x44)
  0x95, 0x0d,        //   Report Count (13)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xf0,        //   Report ID (-16)
  0x09, 0x47,        //   Usage (0x47)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xf1,        //   Report ID (-15)
  0x09, 0x48,        //   Usage (0x48)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xf2,        //   Report ID (-14)
  0x09, 0x49,        //   Usage (0x49)
  0x95, 0x0f,        //   Report Count (15)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa7,        //   Report ID (-89)
  0x09, 0x4a,        //   Usage (0x4A)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa8,        //   Report ID (-88)
  0x09, 0x4b,        //   Usage (0x4B)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xa9,        //   Report ID (-87)
  0x09, 0x4c,        //   Usage (0x4C)
  0x95, 0x08,        //   Report Count (8)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xaa,        //   Report ID (-86)
  0x09, 0x4e,        //   Usage (0x4E)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xab,        //   Report ID (-85)
  0x09, 0x4f,        //   Usage (0x4F)
  0x95, 0x39,        //   Report Count (57)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xac,        //   Report ID (-84)
  0x09, 0x50,        //   Usage (0x50)
  0x95, 0x39,        //   Report Count (57)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xad,        //   Report ID (-83)
  0x09, 0x51,        //   Usage (0x51)
  0x95, 0x0b,        //   Report Count (11)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xae,        //   Report ID (-82)
  0x09, 0x52,        //   Usage (0x52)
  0x95, 0x01,        //   Report Count (1)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xaf,        //   Report ID (-81)
  0x09, 0x53,        //   Usage (0x53)
  0x95, 0x02,        //   Report Count (2)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xb0,        //   Report ID (-80)
  0x09, 0x54,        //   Usage (0x54)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xe0,        //   Report ID (-32)
  0x09, 0x57,        //   Usage (0x57)
  0x95, 0x02,        //   Report Count (2)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xb3,        //   Report ID (-77)
  0x09, 0x55,        //   Usage (0x55)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xb4,        //   Report ID (-76)
  0x09, 0x55,        //   Usage (0x55)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xb5,        //   Report ID (-75)
  0x09, 0x56,        //   Usage (0x56)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xd0,        //   Report ID (-48)
  0x09, 0x58,        //   Usage (0x58)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0x85, 0xd4,        //   Report ID (-44)
  0x09, 0x59,        //   Usage (0x59)
  0x95, 0x3f,        //   Report Count (63)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  // Stock DualShock4/DualSense descriptors cap Feature reports at 64 bytes (1 + 63),
  // In kernel mode (hidclass.sys), this is only a minimum buffer requirement,
  // but user-mode VHF (VhfUm.dll) treats it as a hard allocation cap,
  // while still forwarding larger IOCTL lengths (128 bytes).
  // Add a dummy 128-byte (1 + 127) Feature report so VhfUm allocates enough
  // heap space and avoids buffer overruns when zero-filling the response.
  0x85, 0xfe,        //   Report ID (-2)
  0x09, 0xfe,        //   Usage (0xFE)
  0x95, 0x7f,        //   Report Count (127)
  0xb1, 0x02,        //   Feature (Data,Var,Abs,No Wrap,Linear,Preferred State,No Null Position,Non-volatile)
  0xc0,              // End Collection
};
inline constexpr std::size_t report_descriptor_size = sizeof(report_descriptor);
inline constexpr std::size_t k_ds4_usb_feature_size = lvg::calc_max_feature_report_bytes(report_descriptor);
inline constexpr std::uint8_t calibration_id = 0x02;
inline constexpr std::uint8_t pairing_id = 0x12;
inline constexpr std::uint8_t control_id = 0x14;
inline constexpr std::uint8_t firmware_id = 0xa3;

// Zero sensor bias. +/-8192 gyro counts at +/-512 degrees/s gives 16
// counts/(degree/s); +/-8192 accelerometer counts is +/-1g. USB interleaves
// each gyro axis's positive and negative endpoints (Bluetooth does not).
inline constexpr std::array<std::uint8_t, 37> calibration = {
  0x02, 0, 0, 0, 0, 0, 0,
  0x00, 0x20, 0x00, 0xe0,
  0x00, 0x20, 0x00, 0xe0,
  0x00, 0x20, 0x00, 0xe0,
  0x00, 0x02, 0x00, 0x02,
  0x00, 0x20, 0x00, 0xe0,
  0x00, 0x20, 0x00, 0xe0,
  0x00, 0x20, 0x00, 0xe0,
  0, 0
};

// USB protocol revision, separate from our driver package version. Native
// consumers read the little-endian word at offset 35 and require >=0x3100.
// Build date/time remain empty: this is our implementation, not factory data.
inline constexpr std::array<std::uint8_t, 49> firmware = [] {
  std::array<std::uint8_t, 49> value {};
  value[0] = firmware_id;
  value[34] = 0x01;
  value[36] = 0x43;
  value[37] = 0x03;
  value[41] = 0x51;
  value[43] = 0x05;
  value[46] = 0x80;
  value[47] = 0x03;
  return value;
}();

struct feature_state {
  // Pairing-report byte order, least-significant address octet first.
  std::array<std::uint8_t, 6> address {0x44, 0x41, 0x50, 0x47, 0x56, 0x02};
  bool sensors_enabled = true;
};

// libScePad overlays ReportFeatureInMacAll: client MAC, then 0x08 0x25 0x00,
// then host MAC. Dying Light's libScePad 1.0.4.1 only reverses the MAC, but
// later Sony PC libraries read those three bytes as part of the struct.
inline void fill_pairing(std::uint8_t *buffer, const std::array<std::uint8_t, 6> &address) noexcept {
  buffer[0] = pairing_id;
  std::memcpy(buffer + 1, address.data(), address.size());
  buffer[7] = 0x08;
  buffer[8] = 0x25;
  buffer[9] = 0x00;
  std::memset(buffer + 10, 0, 6);
}

// Return the actual wire length, not the caller's maximum HID feature size.
// Clear any successful response's tail: VHF may reuse a larger report buffer.
inline std::size_t get_feature(std::uint8_t id, std::uint8_t *buffer,
                               std::size_t capacity, const feature_state &state) noexcept {
  std::size_t length = 0;
  switch (id) {
    case calibration_id: length = calibration.size(); break;
    case pairing_id: length = 16; break;
    case control_id: length = 17; break;
    case firmware_id: length = firmware.size(); break;
    default: return 0;
  }
  const std::size_t safe_capacity = (std::min)(capacity, k_ds4_usb_feature_size);
  if (buffer == nullptr || length == 0 || safe_capacity < length) return 0;
  std::memset(buffer, 0, safe_capacity);
  buffer[0] = id;
  switch (id) {
    case calibration_id: std::memcpy(buffer, calibration.data(), length); break;
    case firmware_id: std::memcpy(buffer, firmware.data(), length); break;
    case pairing_id: fill_pairing(buffer, state.address); break;
    case control_id: buffer[1] = state.sensors_enabled ? 0x02 : 0; break;
  }
  return length;
}

// Native USB hosts enable sensor reporting with feature 0x14, command 0x02.
// Our USB reports already carry sensors. Record this supported command and
// reject other feature writes instead of acknowledging unimplemented commands.
inline bool set_feature(std::uint8_t id, const std::uint8_t *buffer,
                        std::size_t size, feature_state &state) noexcept {
  if (id != control_id || buffer == nullptr || size < 17 ||
      buffer[0] != id || buffer[1] != 0x02) return false;
  for (std::size_t i = 2; i < 17; ++i) {
    if (buffer[i] != 0) return false;
  }
  state.sensors_enabled = true;
  return true;
}
}  // namespace lvg::ds4_usb
