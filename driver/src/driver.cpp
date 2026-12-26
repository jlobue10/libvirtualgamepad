// Copyright (c) 2026 Chase Payne
// SPDX-License-Identifier: MIT

// This is a UMDF2 VHF source driver, not a HID minidriver. Its WDF device
// exposes a private control interface to Vibeshine; VHF creates the HID child
// for each active controller.
//
// Retire controller and optional keyboard/mouse children on D0 exit and expose
// their loss to the owner.
// This is a source lifecycle safeguard, not proof that a particular Vhf.sys
// power watchdog failure is fixed. Native power/WDK validation remains required.

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <wdf.h>
#include <vhf.h>
#include <cfgmgr32.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <tuple>
#include <new>
#include <type_traits>

#include "keyboard_mouse_native.h"
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
#include "ordered_mouse_binding.h"
#endif

#include "libvirtualgamepad/protocol.h"
#include "dualsense.h"
#include "steam_controller.h"
#include "steam_haptic_queue.h"
#include "dualshock4.h"
#include "pid_ff.h"
#include "profile.h"
#include "report_pump.h"
#include "switch_pro.h"
#include "xbox_one.h"
#include "xbox_series.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
  #define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {

// Microseconds from the performance counter, for the Steam Controller report
// clock and its grip-sense window (steam_controller.h).
std::uint64_t now_us() noexcept {
  static LARGE_INTEGER frequency {};
  if (frequency.QuadPart == 0) {
    QueryPerformanceFrequency(&frequency);
  }
  LARGE_INTEGER counter {};
  QueryPerformanceCounter(&counter);
  if (frequency.QuadPart <= 0) {
    return 0;
  }
  const auto ticks = static_cast<std::uint64_t>(counter.QuadPart);
  const auto hz = static_cast<std::uint64_t>(frequency.QuadPart);
  return (ticks / hz) * 1'000'000u + ((ticks % hz) * 1'000'000u) / hz;
}

using lvg::driver::encode_generic_feedback;
using lvg::driver::encode_generic_input;
using lvg::driver::find_profile;
using lvg::driver::generic_input_report;
using lvg::driver::generic_output_report;
using lvg::driver::k_generic_input_report_id;
using lvg::driver::k_generic_output_report_id;
using lvg::driver::pid_engine;
using lvg::driver::pid_rumble_t;
using lvg::driver::profile_definition;

// How often playing force-feedback effects are advanced. Envelopes and finite
// durations only need to look continuous to a human hand, and the timer stops
// itself as soon as nothing is playing.
constexpr LONG k_pid_tick_ms = 10;

// The Steam Controller (2026) streams its state report at ~250 Hz whether or
// not anything changed, and Steam paces its gyro integration and smoothing on
// that cadence. While this timer's worker runs, it is the only sender of a
// slot's state reports: a client's input, touch and motion updates change the
// state (and queue their button and touch edges in order), and each tick sends
// the oldest queued edge or else the newest state, so two state reports are
// never closer than a tick (see sc26_holds_state). It runs only while a Steam
// Controller slot is active and stops itself when none is left.
constexpr LONG k_sc26_tick_ms = 4;
// The keep-alive is armed for k_sc26_tick_ms after every state report that
// goes out, so a tick normally finds the state exactly that old; the lower
// threshold only tolerates an early wake.
constexpr std::uint64_t k_sc26_resend_after_us = 3000;
// The real unit reports battery (0x43) unprompted about every 3.5 s; the
// keep-alive does the same between the client's own battery updates.
constexpr std::uint64_t k_sc26_battery_period_us = 3500000;
// Steam Controller haptic reports are kept in order and in number (a pulse's
// two per-side stops arrive 0.7 ms apart; a click is repeated to keep a pad
// buzzing), which one pending feedback slot would coalesce.
constexpr std::uint8_t k_haptic_queue_capacity = 8;
// Steam's settings writes travel ahead of haptics and are never coalesced:
// connect-time setup is one 20-triple write (three events) and the controller
// UI adds a few more. Eight events hold two full writes between polls.
constexpr std::uint8_t k_settings_queue_capacity = 8;
// A 64-byte SET_SETTINGS_VALUES carries twenty triples: three events.
constexpr std::size_t k_settings_events_per_write = 3;

enum class slot_state : std::uint8_t {
  empty,
  starting,
  active,
  stopping,
  // Deleted because the device left D0. The slot keeps its owner so that
  // owner's requests report STATUS_DEVICE_REMOVED rather than an unknown
  // controller; destroying or re-creating it releases the slot.
  lost,
};

struct device_context;
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
struct keyboard_mouse_slot;
struct keyboard_mouse_callback_context {
  device_context *parent;
  keyboard_mouse_slot *slot;
  std::uint64_t generation;
  volatile LONG retired;
  volatile LONG active_entries;
  SRWLOCK entry_lock;
  CONDITION_VARIABLE entry_drained;
};
struct keyboard_mouse_slot {
  device_context *parent;
  VHFHANDLE vhf;
  keyboard_mouse_callback_context *callback_context;
  std::uint64_t generation;
  WDFFILEOBJECT owner;
  slot_state state;
  lvg::driver::keyboard_mouse_endpoint core;
  HID_XFER_PACKET read_transfer;
  GUID container_id;
  wchar_t instance_id[32];
  // Callback pumps own these fields under rundown_lock. No lock is held across
  // VhfReadReportSubmit; stop closes admission, then waits for both counters.
  SRWLOCK rundown_lock;
  CONDITION_VARIABLE rundown_drained;
  ULONG submit_owners;
  bool pump_active;
  bool rundown_stopping;
};
struct keyboard_mouse_file_context {
  bool cleanup_started;
  ULONG opener_process_id;
  HANDLE opener_process;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(keyboard_mouse_file_context, get_keyboard_mouse_file_context);
#endif

struct controller_slot {
  std::uint64_t generation; // Reject stale child snapshots after slot reuse.

  device_context *parent;
  VHFHANDLE vhf;
  WDFFILEOBJECT owner;
  lvg::profile selected_profile;
  std::uint32_t controller_id;
  slot_state state;
  bool feedback_pending;
  lvg::feedback_event feedback;
  // Haptic reports of a Steam Controller, oldest first; drained one per poll
  // ahead of `feedback`. The oldest ordinary event is dropped when full.
  lvg::feedback_event haptic_queue[k_haptic_queue_capacity];
  std::uint8_t haptic_head;
  std::uint8_t haptic_count;
  // Steam's settings writes for a Steam Controller, oldest first; drained
  // ahead of `haptic_queue`. The oldest is dropped when full.
  lvg::feedback_event settings_queue[k_settings_queue_capacity];
  std::uint8_t settings_head;
  std::uint8_t settings_count;
  // Events the two rings above threw away because the host did not poll in
  // time. Written under state_lock, monotonic until reset_slot zeroes the
  // slot, and read back by ioctl_query_info with a controller_id_request
  // (feedback_counters_of) together with the pump's dropped transitions and
  // the feature channel's unknown commands.
  std::uint32_t haptic_evicted;
  std::uint32_t settings_evicted;
  // A report reserved under state_lock until VhfReadReportSubmit returns.
  // Teardown nulls `vhf`, waits for zero, then deletes:
  // VhfDelete only waits for VHF's own callbacks, not for the keep-alive
  // worker or an IOCTL that already holds the handle.
  std::uint32_t submits_in_flight;
  // Output reports update independently enabled fields. Keep the full state
  // across polls so coalescing never drops rumble or the other trigger.
  lvg::playstation_output_feedback playstation_feedback;
  // Set from the profile, so an output report is only interpreted as PID when
  // the descriptor actually declared the PID collection.
  bool force_feedback;
  bool pid_rumble_valid;
  pid_rumble_t pid_rumble;
  // A PlayStation report carries buttons, motion, touch, and battery together,
  // so each arrives on its own IOCTL and is folded into one accumulated state.
  // The last input state is kept so a touch or motion update can rebuild and
  // resend the whole report, the way real hardware streams it.
  bool have_last_input;
  lvg::input_state_request last_input;
  lvg::driver::ds4_state ds4;
  lvg::driver::ds5_state ds5;
  lvg::driver::switch_state switch_pro;
  lvg::driver::sc26_state sc26;
  // Sequence byte of the next Steam Controller state report handed to VHF. The
  // encoder numbers reports as it builds them, but the pump keeps only the newest
  // analog-only report when VHF is busy, so numbering at submission is what keeps
  // the stream Steam reads consecutive, like the unit's.
  std::uint8_t sc26_wire_sequence;
  // The keep-alive tick had a state report due and could not send it: VHF had
  // no read pending, a battery or haptic-ack aside was next in line, or an
  // earlier submit was still inside VHF. The next take outside the tick may
  // then send a state report at once. Cleared when a state report is taken.
  bool sc26_report_owed;
  // Paces input reports so reads do not always complete instantly, which would
  // leave a polling application spinning.
  lvg::driver::report_pump pump;
  // Both the packet and its pump-owned payload survive submission until VHF
  // grants the next read and VhfReadReportSubmit has returned. Teardown keeps
  // them valid through VhfDelete.
  HID_XFER_PACKET read_transfer;
  // VHF does not copy these, so they live for as long as the child does.
  GUID container_id;
  wchar_t instance_id[32];
  // Zeroed by reset_slot and initialized by create_controller: WDF allocates
  // the device context as raw memory, so no constructor runs for this member.
  pid_engine pid;
};

struct device_context {
  WDFWAITLOCK lifetime_gate;
  WDFWAITLOCK state_lock;
  WDFIOTARGET local_vhf_target;
  HANDLE vhf_file_handle;
  bool vhf_target_open;
  bool stopping;
  // Set between EvtDeviceD0Entry and EvtDeviceD0Exit. Child creation and
  // callback/report admission require it, including the optional KM endpoint.
  bool powered;
  WDFTIMER pid_timer;
  // Steam Controller keep-alive: a worker thread on a high-resolution waitable
  // timer (see start_sc26_keepalive). A WDFTIMER cannot hold a 4 ms cadence in
  // UMDF: it fires on the system clock interrupt and UseHighResolutionTimer is
  // KMDF-only (WdfTimerCreate refuses it here).
  HANDLE sc26_keepalive_timer;
  HANDLE sc26_keepalive_stop;
  HANDLE sc26_keepalive_thread;
  bool sc26_timer_running;
  // The worker found no Steam Controller with a VHF read pending and left the
  // timer unarmed; the next readiness callback arms it again (arm_sc26_keepalive
  // clears this). Keeps a 250 Hz wake-up from running while nobody reads.
  bool sc26_timer_parked;
  controller_slot controllers[lvg::k_max_controllers];
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  keyboard_mouse_slot keyboard_mouse;
#endif
};

struct target_context {
  device_context *device;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(device_context, get_device_context);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(target_context, get_target_context);

EVT_WDF_DRIVER_DEVICE_ADD evt_device_add;
EVT_WDF_DEVICE_PREPARE_HARDWARE evt_prepare_hardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE evt_release_hardware;
EVT_WDF_DEVICE_D0_ENTRY evt_d0_entry;
EVT_WDF_DEVICE_D0_EXIT evt_d0_exit;
EVT_WDF_OBJECT_CONTEXT_CLEANUP evt_vhf_target_cleanup;
EVT_WDF_DEVICE_FILE_CREATE evt_file_create;
EVT_WDF_FILE_CLOSE evt_file_close;
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
EVT_WDF_FILE_CLEANUP evt_keyboard_mouse_file_cleanup;
#endif

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL evt_io_device_control;
EVT_VHF_ASYNC_OPERATION evt_vhf_write_report;
EVT_VHF_ASYNC_OPERATION evt_vhf_get_feature;
EVT_VHF_ASYNC_OPERATION evt_vhf_get_input_report;
EVT_VHF_READY_FOR_NEXT_READ_REPORT evt_vhf_ready_for_next_report;
EVT_VHF_ASYNC_OPERATION evt_vhf_set_feature;
EVT_VHF_CLEANUP evt_vhf_cleanup;
EVT_WDF_TIMER evt_pid_tick;
EVT_WDF_OBJECT_CONTEXT_CLEANUP evt_device_cleanup;
void start_sc26_keepalive(device_context *context) noexcept;
void stop_sc26_keepalive(device_context *context) noexcept;
void arm_sc26_keepalive(device_context *context) noexcept;
void wait_for_submits(device_context *context, controller_slot &slot) noexcept;

// Defined below with the PlayStation submit helpers; create_controller needs it
// to decide whether to register the feature-report callbacks.
[[nodiscard]] bool is_playstation(lvg::profile profile) noexcept;
[[nodiscard]] bool is_xbox(lvg::profile profile) noexcept;
[[nodiscard]] bool is_steam_controller(lvg::profile profile) noexcept;

// Base for each controller's container identity. The low byte is replaced with
// the controller index so every slot is its own physical device to Windows.
constexpr GUID k_controller_container_base {
  0x9a2f1c74,
  0x6b83,
  0x4d51,
  {0xa7, 0x0e, 0x35, 0x1d, 0xc6, 0x84, 0x00, 0x00}
};

// Writes "VibeshineGamepad<n>" without pulling in a formatting library.
void format_instance_id(wchar_t *const out, const std::size_t capacity, const std::uint32_t index) noexcept {
  constexpr wchar_t prefix[] = L"VibeshineGamepad";
  const std::size_t prefix_length = RTL_NUMBER_OF(prefix) - 1;
  if (capacity < prefix_length + 4) {
    if (capacity > 0) {
      out[0] = L'\0';
    }
    return;
  }

  std::size_t position = 0;
  for (; position < prefix_length; ++position) {
    out[position] = prefix[position];
  }
  if (index >= 10) {
    out[position++] = static_cast<wchar_t>(L'0' + (index / 10) % 10);
  }
  out[position++] = static_cast<wchar_t>(L'0' + index % 10);
  out[position] = L'\0';
}

void lock_context(device_context *const context) noexcept {
  WdfWaitLockAcquire(context->state_lock, nullptr);
}

void unlock_context(device_context *const context) noexcept {
  WdfWaitLockRelease(context->state_lock);
}

void lock_lifetime(device_context *const context) noexcept {
  WdfWaitLockAcquire(context->lifetime_gate, nullptr);
}

void unlock_lifetime(device_context *const context) noexcept {
  WdfWaitLockRelease(context->lifetime_gate);
}

// Opening the local I/O target by file is a create against this device's own
// stack, so it only succeeds once PnP has started the device. Callers own the
// lifetime gate; the open is idempotent so both the start path and the first
// controller creation can drive it.
[[nodiscard]] NTSTATUS ensure_vhf_target_open(device_context *const context) noexcept {
  lock_context(context);
  const WDFIOTARGET target = context->local_vhf_target;
  const bool opened = context->vhf_file_handle != nullptr;
  const bool stopping = context->stopping;
  unlock_context(context);

  if (opened) {
    return STATUS_SUCCESS;
  }
  if (stopping || target == nullptr) {
    return STATUS_DEVICE_NOT_READY;
  }

  WDF_IO_TARGET_OPEN_PARAMS open_params;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_FILE(&open_params, nullptr);
  const NTSTATUS status = WdfIoTargetOpen(target, &open_params);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  const HANDLE file_handle = WdfIoTargetWdmGetTargetFileHandle(target);
  if (file_handle == nullptr) {
    WdfIoTargetClose(target);
    return STATUS_DEVICE_NOT_READY;
  }

  lock_context(context);
  context->vhf_file_handle = file_handle;
  context->vhf_target_open = true;
  unlock_context(context);
  return STATUS_SUCCESS;
}

#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
[[nodiscard]] bool previous_instance_present(const wchar_t *instance_id) noexcept;
#include "ordered_mouse_binding.inc"
#include "keyboard_mouse_native.inc"
#endif

[[nodiscard]] bool is_owned_by(
  const controller_slot &slot,
  const WDFFILEOBJECT owner) noexcept {
  return slot.owner == owner;
}

// Caller holds state_lock. VHF can enter any registered report callback from
// VhfStart itself. A published handle identifies initialized callback storage;
// Starting remains private to the creator and is not client-visible Active.
[[nodiscard]] bool accepts_vhf_callbacks(const controller_slot &slot) noexcept {
  return !slot.parent->stopping && slot.parent->powered && slot.vhf != nullptr &&
         (slot.state == slot_state::starting || slot.state == slot_state::active);
}

void reset_slot(controller_slot *slot) noexcept {
  auto *const parent = slot->parent;
  const auto controller_id = slot->controller_id;
  const auto generation = slot->generation;
  std::memset(slot, 0, sizeof(*slot));
  slot->parent = parent;
  slot->controller_id = controller_id;
  slot->state = slot_state::empty;
  slot->generation = generation + 1;
}

// The status for a request from owner naming a controller that is not active.
// The caller owns state_lock.
[[nodiscard]] NTSTATUS inactive_controller_status(
  const controller_slot &slot,
  const WDFFILEOBJECT owner) noexcept {
  return is_owned_by(slot, owner) && slot.state == slot_state::lost
           ? STATUS_DEVICE_REMOVED
           : STATUS_DEVICE_NOT_READY;
}

// A failed or malformed enumeration must never authorize reuse of an instance
// ID. Take one snapshot only: PnP removal can complete after resume, so retrying
// belongs to the caller rather than blocking this sequential control queue.
[[nodiscard]] bool previous_instance_present(const wchar_t *const instance_id) noexcept {
  constexpr ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
  ULONG length = 0;
  if (CM_Get_Device_ID_List_SizeW(&length, L"HID", flags) != CR_SUCCESS ||
      length == 0 || length > 1024 * 1024) {
    return true;
  }
  auto *const list = static_cast<wchar_t *>(HeapAlloc(GetProcessHeap(), 0, length * sizeof(wchar_t)));
  if (list == nullptr) return true;
  const CONFIGRET result = CM_Get_Device_ID_ListW(L"HID", list, length, flags);
  bool present = true;
  if (result == CR_SUCCESS && list[length - 1] == L'\0' &&
      (length == 1 || list[length - 2] == L'\0')) {
    present = false;
    for (const wchar_t *id = list; *id != L'\0'; id += wcslen(id) + 1) {
      const wchar_t *const suffix = wcsrchr(id, L'&');
      if (suffix != nullptr && _wcsicmp(suffix + 1, instance_id) == 0) {
        present = true;
        break;
      }
    }
  }
  HeapFree(GetProcessHeap(), 0, list);
  return present;
}

[[nodiscard]] bool previous_child_present(const controller_slot &slot) noexcept {
  wchar_t instance_id[sizeof(controller_slot::instance_id) / sizeof(wchar_t)] {};
  format_instance_id(instance_id, RTL_NUMBER_OF(instance_id), slot.controller_id);
  return previous_instance_present(instance_id);
}

// Use only before a VHF handle exists or after synchronous deletion returns.
// The slot owns report buffers that callbacks/retained reads may still use.
void release_starting_slot(
  device_context *const context,
  controller_slot *const slot,
  const WDFFILEOBJECT owner) noexcept {
  lock_context(context);
  if (slot->owner == owner &&
      (slot->state == slot_state::starting || slot->state == slot_state::stopping)) {
    reset_slot(slot);
  }
  unlock_context(context);
}

// Detaches the VHF handle before calling VhfDelete. A VHF output callback can
// still arrive while VhfDelete waits, but it will observe stopping state and
// complete without publishing a new feedback event.
void destroy_owned_controller(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const std::uint32_t controller_id) noexcept {
  if (controller_id >= lvg::k_max_controllers) {
    return;
  }

  auto &slot = context->controllers[controller_id];
  VHFHANDLE vhf = nullptr;

  lock_lifetime(context);
  lock_context(context);
  if (!is_owned_by(slot, owner) || slot.state == slot_state::empty) {
    unlock_context(context);
    unlock_lifetime(context);
    return;
  }

  if (slot.state == slot_state::starting) {
    // VhfStart may invoke callbacks before it returns. The creator owns the
    // uncommitted handle and will delete it when it observes this state.
    slot.state = slot_state::stopping;
    unlock_context(context);
    unlock_lifetime(context);
    return;
  }
  if (slot.state == slot_state::lost) {
    // EvtDeviceD0Exit already deleted the VHF device.
    reset_slot(&slot);
    unlock_context(context);
    unlock_lifetime(context);
    return;
  }

  slot.state = slot_state::stopping;
  slot.feedback_pending = false;
  slot.haptic_count = 0;
  slot.settings_count = 0;
  vhf = slot.vhf;
  slot.vhf = nullptr;
  unlock_context(context);

  if (vhf != nullptr) {
    wait_for_submits(context, slot);
    VhfDelete(vhf, TRUE);
  }

  lock_context(context);
  if (is_owned_by(slot, owner) && slot.state == slot_state::stopping) {
    reset_slot(&slot);
  }
  unlock_context(context);
  unlock_lifetime(context);
}

[[nodiscard]] NTSTATUS create_controller(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::create_controller_request &request) noexcept {
  if (request.controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }
  if (request.reserved != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  const profile_definition *const definition = find_profile(request.requested_profile);
  if (definition == nullptr) {
    return STATUS_NOT_SUPPORTED;
  }

  auto &slot = context->controllers[request.controller_id];

  // An owner may re-create a controller lost to a power transition in place.
  const auto available = [&] {
    return slot.state == slot_state::empty ||
           (slot.state == slot_state::lost && is_owned_by(slot, owner));
  };

  lock_context(context);
  const bool powered = context->powered;
  const bool stopping = context->stopping;
  const bool slot_available = available();
  const auto generation = slot.generation;
  unlock_context(context);
  if (stopping) return STATUS_DEVICE_NOT_READY;
  if (!powered) {
    return STATUS_DEVICE_POWERED_OFF;
  }
  if (!slot_available) {
    return STATUS_DEVICE_BUSY;
  }
  // Do not hold the lifetime gate across Configuration Manager calls. Their
  // execution time is OS-owned. Revalidate power and slot generation afterward.
  const bool child_present = previous_child_present(slot);

  // The lifetime gate is distinct from state_lock. VhfStart can invoke the
  // output callback before returning, and that callback needs state_lock.
  // Holding only the outer gate across VHF calls prevents target cleanup from
  // invalidating the FileHandle without deadlocking the callback.
  lock_lifetime(context);
  lock_context(context);
  if (context->stopping) {
    unlock_context(context);
    unlock_lifetime(context);
    return STATUS_DEVICE_NOT_READY;
  }
  if (!context->powered) {
    unlock_context(context);
    unlock_lifetime(context);
    return STATUS_DEVICE_POWERED_OFF;
  }
  if (!available() || slot.generation != generation || child_present) {
    unlock_context(context);
    unlock_lifetime(context);
    return STATUS_DEVICE_BUSY;
  }

  reset_slot(&slot);
  slot.owner = owner;
  slot.selected_profile = request.requested_profile;
  slot.state = slot_state::starting;
  slot.feedback_pending = false;
  slot.playstation_feedback = {};
  slot.force_feedback = definition->force_feedback;
  slot.pid_rumble_valid = false;
  slot.pid_rumble = {};
  // reset_slot zeroed this storage, so the engine has to be put into its
  // documented initial state explicitly before any report can reach it.
  slot.pid.reset();
  slot.have_last_input = false;
  slot.last_input = {};
  slot.ds4.reset();
  slot.ds4.features.address[0] = static_cast<std::uint8_t>(request.controller_id);
  slot.ds5.reset();
  slot.ds5.features.address[0] = static_cast<std::uint8_t>(request.controller_id);
  slot.switch_pro.reset();
  slot.sc26.reset();
  slot.sc26_wire_sequence = 0;
  slot.sc26_report_owed = false;
  // Per-slot serial so two virtual Steam Controllers never collide in Steam.
  slot.sc26.features.unit_serial[9] = static_cast<char>('0' + (request.controller_id / 10) % 10);
  slot.sc26.features.unit_serial[10] = static_cast<char>('0' + request.controller_id % 10);
  slot.pump.reset();
  unlock_context(context);

  // The start path already opens this target. Retrying here keeps a source
  // device that started before its own stack could answer a create usable.
  const NTSTATUS open_status = ensure_vhf_target_open(context);
  if (!NT_SUCCESS(open_status)) {
    release_starting_slot(context, &slot, owner);
    unlock_lifetime(context);
    return open_status;
  }

  lock_context(context);
  const HANDLE file_handle = context->vhf_file_handle;
  unlock_context(context);
  if (file_handle == nullptr) {
    release_starting_slot(context, &slot, owner);
    unlock_lifetime(context);
    return STATUS_DEVICE_NOT_READY;
  }

  // State is completely initialized before VhfStart: the framework is allowed
  // to enter an output callback before VhfStart returns.
  VHF_CONFIG config;
  VHF_CONFIG_INIT(
    &config,
    file_handle,
    static_cast<USHORT>(definition->report_descriptor_size),
    const_cast<PUCHAR>(definition->report_descriptor));
  config.VhfClientContext = &slot;
  config.EvtVhfAsyncOperationWriteReport = evt_vhf_write_report;
  config.EvtVhfCleanup = evt_vhf_cleanup;
  // Without this the driver never learns when VHF will take another report and
  // has to guess, which is what makes a device readable without pause.
  config.EvtVhfReadyForNextReadReport = evt_vhf_ready_for_next_report;
  // Answers HidD_GetInputReport, which some applications use to read an initial
  // state instead of waiting for the first change.
  config.EvtVhfAsyncOperationGetInputReport = evt_vhf_get_input_report;

  // Give each controller its own identity. Sharing the parent's container makes
  // several controllers look like one device to anything that groups by
  // physical device, and without a distinct instance two controllers of the
  // same model can collide on their device path.
  slot.container_id = k_controller_container_base;
  slot.container_id.Data4[7] = static_cast<UCHAR>(request.controller_id);
  config.ContainerID = slot.container_id;
  format_instance_id(slot.instance_id, RTL_NUMBER_OF(slot.instance_id), request.controller_id);
  config.InstanceID = slot.instance_id;
  config.InstanceIDLength =
    static_cast<USHORT>((wcslen(slot.instance_id) + 1) * sizeof(wchar_t));
  // Without an identity the HID child enumerates as VID/PID 0000:0000, which
  // leaves Windows and applications nothing to match on.
  config.VendorID = definition->vendor_id;
  config.ProductID = definition->product_id;
  config.VersionNumber = definition->version_number;
  if (definition->hardware_ids != nullptr && definition->hardware_ids_bytes != 0) {
    // Keep GameInput's PnP identity consistent with HID attributes. Xbox IDs
    // additionally carry IG_00 to attach xinputhid.sys. These runtime IDs never
    // appear in the signed INF.
    config.HardwareIDs = const_cast<PWSTR>(definition->hardware_ids);
    config.HardwareIDsLength = static_cast<USHORT>(definition->hardware_ids_bytes);
  }
  if (definition->force_feedback || is_playstation(definition->id) ||
      is_steam_controller(definition->id)) {
    // DirectInput discovers effect capacity through feature reports, and a
    // PlayStation controller is only recognized as one by hosts that can read
    // its calibration, pairing, and firmware features. Steam configures its own
    // controller entirely through feature reports.
    config.EvtVhfAsyncOperationGetFeature = evt_vhf_get_feature;
    config.EvtVhfAsyncOperationSetFeature = evt_vhf_set_feature;
  }

  VHFHANDLE vhf = nullptr;
  NTSTATUS status = VhfCreate(&config, &vhf);
  if (!NT_SUCCESS(status)) {
    release_starting_slot(context, &slot, owner);
    unlock_lifetime(context);
    return status;
  }

  // Publish the handle before starting, with all callback state initialized.
  // The lifetime gate pins the target and prevents another creator/teardown;
  // callbacks take only state_lock, which must not span a VHF call.
  lock_context(context);
  slot.vhf = vhf;
  unlock_context(context);

  status = VhfStart(vhf);

  bool adopted = false;
  lock_context(context);
  if (NT_SUCCESS(status) && !context->stopping && context->powered &&
      slot.owner == owner && slot.state == slot_state::starting) {
    slot.state = slot_state::active;
    adopted = true;
  } else {
    // Stop admitting reports before deletion. Keep profile, packet and pump
    // storage intact until VhfDelete has drained callbacks and retained reads.
    slot.state = slot_state::stopping;
    slot.feedback_pending = false;
    slot.vhf = nullptr;
  }
  unlock_context(context);

  if (!adopted) {
    VhfDelete(vhf, TRUE);
    release_starting_slot(context, &slot, owner);
    unlock_lifetime(context);
    return NT_SUCCESS(status) ? STATUS_CANCELLED : status;
  }

  unlock_lifetime(context);
  return STATUS_SUCCESS;
}

[[nodiscard]] NTSTATUS destroy_controller(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::controller_id_request &request) noexcept {
  if (request.controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }

  auto &slot = context->controllers[request.controller_id];
  lock_context(context);
  const bool owned = is_owned_by(slot, owner);
  const bool exists = slot.state != slot_state::empty;
  unlock_context(context);

  // reset_slot clears the owner, so test for emptiness first: a controller the
  // client never created is "not found", not "someone else's".
  if (!exists) {
    return STATUS_NOT_FOUND;
  }
  if (!owned) {
    return STATUS_ACCESS_DENIED;
  }

  destroy_owned_controller(context, owner, request.controller_id);
  return STATUS_SUCCESS;
}

// Numbers a Steam Controller state report as it leaves for VHF. Call under
// state_lock with the report just taken from the pump.
void stamp_sc26_sequence(controller_slot &slot, lvg::driver::report_buffer &report) noexcept {
  if (report.report_id == lvg::driver::k_sc26_input_report_id && report.length > 1 &&
      is_steam_controller(slot.selected_profile)) {
    report.data[1] = slot.sc26_wire_sequence++;
  }
}

// True while a Steam Controller slot's state reports wait for the keep-alive
// tick. A streaming client delivers its packets in bursts and gaps (a Bluetooth
// controller's 15 ms interval, the network's jitter). A state report per packet
// put those arrival times on the wire: a report half a millisecond after the
// previous one carrying a whole interval of trackpad travel, which Steam reads
// as a speed many times the finger's and keeps as the trackball's momentum when
// the finger lifts. The real unit never does that: one report per ~4 ms, each
// with the position of that moment. So outside the tick only replies and asides
// are taken (report_pump::take_unless) unless the tick left a state report owed.
// Without a worker (no timer, the cadence not started, or parked because nobody
// reads) reports go out as they are queued, and the first one restarts the
// cadence; the input state that starts a worker passes sc26_state_due for the
// same reason. The readiness callback un-parks the worker before it takes
// (evt_vhf_ready_for_next_report), so a parked worker releases a state report
// there only when a due tick left it owed. Call under state_lock.
[[nodiscard]] bool sc26_holds_state(const device_context *const context, const controller_slot &slot) noexcept {
  return is_steam_controller(slot.selected_profile) && context->sc26_keepalive_timer != nullptr &&
         context->sc26_timer_running && !context->sc26_timer_parked && !slot.sc26_report_owed;
}

// A report just taken from the pump for VHF: number it, and when it is a Steam
// Controller state report, mark the clock the keep-alive goes by and (unless the
// caller arms once for every slot afterwards) re-arm the timer. Stamping at take
// time rather than at enqueue keeps the cadence measured from the report that
// went on the wire, also when a snapshot waited for the readiness callback. The
// report's own microsecond clock gets the same time: a button or touch edge is
// encoded when the client's packet arrives and may wait for the tick, and Steam
// measures gyro and trackpad travel against the differences of that field.
// Call under state_lock.
void mark_sc26_report_taken(
  device_context *const context,
  controller_slot &slot,
  lvg::driver::report_buffer &report,
  const bool rearm_keepalive) noexcept {
  stamp_sc26_sequence(slot, report);
  if (report.report_id == lvg::driver::k_sc26_input_report_id &&
      is_steam_controller(slot.selected_profile)) {
    const std::uint64_t now = now_us();
    slot.sc26.last_report_us = now;
    slot.sc26_report_owed = false;
    if (report.length >= lvg::driver::k_sc26_timestamp_offset + sizeof(std::uint32_t)) {
      const auto stamp = static_cast<std::uint32_t>(now);
      std::memcpy(report.data + lvg::driver::k_sc26_timestamp_offset, &stamp, sizeof(stamp));
    }
    if (rearm_keepalive) {
      arm_sc26_keepalive(context);
    }
  }
}

// Spins until no submission that copied this slot's handle is still inside
// VhfReadReportSubmit. Called without state_lock after slot.vhf was nulled,
// so nothing new can start; a submit is a few microseconds.
void wait_for_submits(device_context *const context, controller_slot &slot) noexcept {
  for (;;) {
    lock_context(context);
    const bool busy = slot.submits_in_flight != 0;
    unlock_context(context);
    if (!busy) {
      return;
    }
    SwitchToThread();
  }
}

// Caller holds state_lock and has checked accepts_vhf_callbacks. A readiness
// callback during a submit grants credit but leaves the packet untouched.
// While the keep-alive tick paces a Steam Controller slot (sc26_holds_state) a
// queued state report, and whatever is queued behind it, stays queued for the
// tick; replies and asides are still taken. The tick, and the input state that
// starts the worker, pass sc26_state_due to take whatever is next.
[[nodiscard]] VHFHANDLE take_report_locked(
  device_context *const context,
  controller_slot &slot,
  const bool rearm_keepalive,
  const bool sc26_state_due) noexcept {
  if (slot.submits_in_flight != 0) {
    return nullptr;
  }

  auto *const taken = !sc26_state_due && sc26_holds_state(context, slot)
                        ? slot.pump.take_unless(lvg::driver::k_sc26_input_report_id)
                        : slot.pump.take();
  if (taken == nullptr) {
    return nullptr;
  }

  mark_sc26_report_taken(context, slot, *taken, rearm_keepalive);
  slot.read_transfer = {taken->data, taken->length, taken->report_id};
  ++slot.submits_in_flight;
  return slot.vhf;
}

// The queueing half of pump_report, for a caller that already holds
// state_lock: queues `data` (if any) and takes the next report VHF can accept,
// capturing the handle and counting the submission in flight. The
// caller releases the lock and finishes with submit_taken(). Encoding and
// queueing under one lock hold keeps a resend of older state from landing
// behind a newer input that was encoded in between. A Steam Controller state
// report that leaves also marks the clock the keep-alive goes by and re-arms
// it, unless the caller is the keep-alive tick, which arms once at its end.
// While the tick paces a Steam Controller slot (sc26_holds_state) a queued state
// report stays queued here; the tick passes sc26_state_due to take it.
// Admission is accepts_vhf_callbacks: VHF may ask for reports from inside
// VhfStart, so a Starting slot with a published handle is served like an
// Active one; the IOCTL and keep-alive callers gate on Active themselves.
[[nodiscard]] NTSTATUS pump_report_locked(
  device_context *const context,
  controller_slot &slot,
  const void *const data,
  const ULONG length,
  const UCHAR report_id,
  const lvg::driver::report_kind kind,
  VHFHANDLE *const out_vhf,
  const bool rearm_keepalive = true,
  const bool sc26_state_due = false) noexcept {
  *out_vhf = nullptr;
  if (!accepts_vhf_callbacks(slot)) {
    return STATUS_DEVICE_NOT_READY;
  }
  if (data != nullptr) {
    std::ignore = slot.pump.enqueue(data, length, report_id, kind);
  }
  *out_vhf = take_report_locked(context, slot, rearm_keepalive, sc26_state_due);
  return STATUS_SUCCESS;
}

// Submits a report taken by pump_report_locked(). Called without state_lock.
NTSTATUS submit_taken(
  device_context *const context,
  controller_slot &slot,
  VHFHANDLE vhf) noexcept {
  const NTSTATUS status = VhfReadReportSubmit(vhf, &slot.read_transfer);
  for (;;) {
    lock_context(context);
    --slot.submits_in_flight;
    // Consume any credit granted during the call before dropping the lock.
    // With no credit, the pump retains the packet payload for deferred reads.
    // A Steam Controller state report the tick paces is not taken here; one the
    // tick left owed (it found this submit in flight) is.
    vhf = accepts_vhf_callbacks(slot) ? take_report_locked(context, slot, true, false) : nullptr;
    unlock_context(context);

    if (vhf == nullptr) {
      return status;
    }
    std::ignore = VhfReadReportSubmit(vhf, &slot.read_transfer);
  }
}

// Hands one report to VHF if it can take it now, otherwise leaves it queued for
// the readiness callback. Takes state_lock itself and must be called without
// it. The lifetime gate is deliberately not taken: this also runs from inside
// VHF callbacks, where the handle is already guaranteed alive because VhfDelete
// waits for the callback, and taking the gate there would deadlock that wait;
// the in-flight count covers the other callers.
NTSTATUS pump_report(
  device_context *const context,
  controller_slot &slot,
  const void *const data,
  const ULONG length,
  const UCHAR report_id,
  const lvg::driver::report_kind kind) noexcept {
  VHFHANDLE vhf = nullptr;

  lock_context(context);
  // pump_report_locked refuses with STATUS_DEVICE_NOT_READY unless the slot
  // accepts VHF callbacks (accepts_vhf_callbacks): a Starting slot whose handle
  // is published already services reports, a draining one no longer does.
  const NTSTATUS queued = pump_report_locked(context, slot, data, length, report_id, kind, &vhf);
  unlock_context(context);

  if (!NT_SUCCESS(queued) || vhf == nullptr) {
    return queued;
  }
  return submit_taken(context, slot, vhf);
}

// VHF can accept another report. Drain one, preferring initialization replies,
// then ordered transitions, then the newest continuous state. A Steam
// Controller state report the keep-alive tick paces stays queued for the tick.
void evt_vhf_ready_for_next_report(PVOID vhf_client_context) {
  auto *const slot = static_cast<controller_slot *>(vhf_client_context);
  if (slot == nullptr || slot->parent == nullptr) {
    return;
  }

  VHFHANDLE vhf = nullptr;
  auto *const context = slot->parent;
  lock_context(context);
  if (accepts_vhf_callbacks(*slot)) {
    slot->pump.set_ready();
    // The reader is back (Steam reopened the device, or the HID child finished
    // starting): resume the cadence the worker parked. The worker counts as
    // running again before the take, so the take holds a paced state report
    // like any other. A worker is not only parked by a reader that went away:
    // a tick that wakes while this slot's state report is still inside VHF
    // finds no read pending and parks too, a fraction of a millisecond after
    // that report, and taking as "parked" would send a state report queued
    // since then right behind it. Holding it here cannot strand it: the arm
    // below schedules the tick that sends it, no later than one tick after
    // the tick that parked. A worker parked by a tick that was due left the
    // report owed, and that one still leaves now. A slot this callback does
    // not resume for (no input state yet) is not held: the worker stays
    // parked and sc26_holds_state says so.
    const bool resume = context->sc26_timer_parked && slot->have_last_input &&
                        is_steam_controller(slot->selected_profile);
    if (resume) {
      context->sc26_timer_parked = false;
    }
    vhf = take_report_locked(context, *slot, !resume, false);
    if (resume) {
      // Armed once, after the take: a tick after the state report that just
      // left, or else after the tick that parked.
      arm_sc26_keepalive(context);
    }
  }
  unlock_context(context);

  if (vhf != nullptr) {
    std::ignore = submit_taken(context, *slot, vhf);
  }
}

// True when the profile folds touch, motion, and battery into its input report.
[[nodiscard]] bool is_playstation(const lvg::profile profile) noexcept {
  return profile == lvg::profile::dualshock_4 || profile == lvg::profile::dualsense;
}

// Both Xbox profiles take the same rumble report, so the output path treats
// them alike. Only the input report differs, by the Share button.
[[nodiscard]] bool is_xbox(const lvg::profile profile) noexcept {
  return profile == lvg::profile::xbox_series || profile == lvg::profile::xbox_one;
}

// Folds touch, motion and battery like the PlayStation pads, but battery also
// travels in its own report and the control channel is a stateful
// command/reply exchange over feature reports.
[[nodiscard]] bool is_steam_controller(const lvg::profile profile) noexcept {
  return profile == lvg::profile::steam_controller;
}

// Rebuilds and submits a PlayStation input report from the accumulated state.
// The caller owns the lifetime gate and must not hold state_lock.
[[nodiscard]] NTSTATUS submit_playstation_report(
  device_context *const context,
  controller_slot &slot,
  const lvg::driver::report_kind kind) noexcept {
  using namespace lvg::driver;

  lock_context(context);
  if (context->stopping || slot.state != slot_state::active || slot.vhf == nullptr) {
    unlock_context(context);
    return STATUS_DEVICE_NOT_READY;
  }

  // A report is only meaningful once the client has sent at least one input
  // state; before that there are no stick or button values to carry.
  if (!slot.have_last_input) {
    unlock_context(context);
    return STATUS_SUCCESS;
  }

  ds4_input_report ds4_report {};
  ds5_input_report ds5_report {};
  const void *data = nullptr;
  ULONG length = 0;
  UCHAR report_id = 0;

  if (slot.selected_profile == lvg::profile::dualshock_4) {
    ds4_report = encode_ds4_input(slot.last_input, &slot.ds4, now_us());
    data = &ds4_report;
    length = sizeof(ds4_report);
    report_id = k_ds4_input_report_id;
  } else {
    ds5_report = encode_ds5_input(slot.last_input, &slot.ds5, now_us());
    data = &ds5_report;
    length = sizeof(ds5_report);
    report_id = k_ds5_input_report_id;
  }
  unlock_context(context);

  return pump_report(context, slot, data, length, report_id, kind);
}

// Resends the current state for whichever profile owns the slot. Touch, motion
// and battery all arrive as separate IOCTLs but travel inside the device's one
// input report, so each has to rebuild and resend it.
[[nodiscard]] NTSTATUS submit_profile_report(
  device_context *const context,
  controller_slot &slot,
  const lvg::driver::report_kind kind = lvg::driver::report_kind::continuous) noexcept {
  if (is_steam_controller(slot.selected_profile)) {
    lock_context(context);
    if (context->stopping || slot.state != slot_state::active || slot.vhf == nullptr) {
      unlock_context(context);
      return STATUS_DEVICE_NOT_READY;
    }
    if (!slot.have_last_input) {
      unlock_context(context);
      return STATUS_SUCCESS;
    }
    lvg::driver::sc26_tick(&slot.sc26, now_us());
    const lvg::driver::sc26_input_report report =
      lvg::driver::encode_sc26_input(slot.last_input, &slot.sc26);
    // This report is queued without the input path's classify(): a touch, or
    // a motion sample when no worker carries it. Its button word holds the pad
    // touch bits, so it becomes the word the next input state is compared
    // against. Otherwise the input state after every touch DOWN or UP differs
    // by that bit alone and travels as an edge of its own, a tick to itself
    // under the paced cadence, for a change this report already carries.
    slot.pump.record_buttons(lvg::sc26_usb::classify_buttons(slot.sc26.device, report.buttons));
    VHFHANDLE vhf = nullptr;
    const NTSTATUS queued = pump_report_locked(context, slot, &report, sizeof(report),
                                               lvg::driver::k_sc26_input_report_id, kind,
                                               &vhf);
    unlock_context(context);
    if (!NT_SUCCESS(queued) || vhf == nullptr) {
      return queued;
    }
    return submit_taken(context, slot, vhf);
  }
  if (slot.selected_profile != lvg::profile::switch_pro) {
    return submit_playstation_report(context, slot, kind);
  }

  lock_context(context);
  if (context->stopping || slot.state != slot_state::active || slot.vhf == nullptr) {
    unlock_context(context);
    return STATUS_DEVICE_NOT_READY;
  }
  if (!slot.have_last_input) {
    unlock_context(context);
    return STATUS_SUCCESS;
  }

  const lvg::driver::switch_input_report report =
    lvg::driver::encode_switch_input(slot.last_input, &slot.switch_pro);
  unlock_context(context);

  return pump_report(context, slot, &report, sizeof(report),
                     lvg::driver::k_switch_input_report_id,
                     kind);
}

// Shared preamble for the touch, motion, and battery IOCTLs: validate the
// controller and ownership, then hand back the slot for the profile to fold the
// event into. Returns STATUS_SUCCESS when *slot_out is usable.
[[nodiscard]] NTSTATUS begin_state_update(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const std::uint32_t controller_id,
  controller_slot **const slot_out) noexcept {
  if (controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }

  auto &slot = context->controllers[controller_id];
  lock_context(context);
  // The same ladder as destroy/poll_feedback (client.h documents it): an empty
  // slot is "not found", someone else's is "access denied", and only a stopping
  // device or slot is "not ready".
  const bool exists = slot.state != slot_state::empty;
  const bool owned = is_owned_by(slot, owner);
  const bool usable = !context->stopping && owned && exists &&
                      slot.state == slot_state::active && slot.vhf != nullptr;
  const lvg::profile profile = slot.selected_profile;
  const NTSTATUS inactive_status = inactive_controller_status(slot, owner);
  unlock_context(context);

  if (!exists) {
    return STATUS_NOT_FOUND;
  }
  if (!owned) {
    return STATUS_ACCESS_DENIED;
  }
  if (!usable) {
    return inactive_status;
  }
  if (!is_playstation(profile) && profile != lvg::profile::switch_pro &&
      !is_steam_controller(profile)) {
    // Only the PlayStation, Switch Pro and Steam Controller profiles have
    // motion sensors and a battery to report against.
    return STATUS_NOT_SUPPORTED;
  }

  *slot_out = &slot;
  return STATUS_SUCCESS;
}

[[nodiscard]] NTSTATUS submit_touch_state(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::touch_state_request &request) noexcept {
  controller_slot *slot = nullptr;
  lock_lifetime(context);
  NTSTATUS status = begin_state_update(context, owner, request.controller_id, &slot);
  if (!NT_SUCCESS(status)) {
    unlock_lifetime(context);
    return status;
  }

  lock_context(context);
  // Only the PlayStation pads and the Steam Controller have a touch surface;
  // a Switch Pro slot answers "not supported", as client.h documents, rather
  // than "invalid parameter".
  const bool has_touch = slot->selected_profile != lvg::profile::switch_pro;
  const bool applied = has_touch &&
                       (slot->selected_profile == lvg::profile::dualshock_4
                          ? lvg::driver::apply_ds4_touch(request, &slot->ds4)
                          : slot->selected_profile == lvg::profile::dualsense
                              ? lvg::driver::apply_ds5_touch(request, &slot->ds5)
                              : is_steam_controller(slot->selected_profile)
                                  ? lvg::driver::apply_sc26_touch(request, &slot->sc26)
                                  : false);
  const auto touch_event = static_cast<lvg::touch_event>(request.event_type);
  // A Steam Controller pad's last MOVE may still be waiting as the continuous
  // snapshot, for the keep-alive tick (up to 4 ms, see sc26_holds_state) or
  // for VHF's next read. The lift report queued below would supersede it, and
  // the pad's last position, the end of the travel Steam's trackball turns
  // into momentum, would never be on the wire. Queue it ahead of the lift: it
  // leaves first, the lift on the following tick.
  if (applied && is_steam_controller(slot->selected_profile) &&
      (touch_event == lvg::touch_event::up || touch_event == lvg::touch_event::cancel ||
       touch_event == lvg::touch_event::cancel_all)) {
    std::ignore = slot->pump.promote_latest_to_transition();
  }
  unlock_context(context);

  if (!has_touch) {
    unlock_lifetime(context);
    return STATUS_NOT_SUPPORTED;
  }
  if (!applied) {
    unlock_lifetime(context);
    return STATUS_INVALID_PARAMETER;
  }

  const auto kind = touch_event == lvg::touch_event::move || touch_event == lvg::touch_event::hover
                      ? lvg::driver::report_kind::continuous
                      : lvg::driver::report_kind::transition;
  status = submit_profile_report(context, *slot, kind);
  unlock_lifetime(context);
  return status;
}

[[nodiscard]] NTSTATUS submit_motion_state(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::motion_state_request &request) noexcept {
  controller_slot *slot = nullptr;
  lock_lifetime(context);
  NTSTATUS status = begin_state_update(context, owner, request.controller_id, &slot);
  if (!NT_SUCCESS(status)) {
    unlock_lifetime(context);
    return status;
  }

  lock_context(context);
  const bool applied =
    slot->selected_profile == lvg::profile::dualshock_4
      ? lvg::driver::apply_ds4_motion(request, &slot->ds4)
      : slot->selected_profile == lvg::profile::dualsense
          ? lvg::driver::apply_ds5_motion(request, &slot->ds5)
          : is_steam_controller(slot->selected_profile)
              ? lvg::driver::apply_sc26_motion(request, &slot->sc26, now_us())
              : lvg::driver::apply_switch_motion(request, &slot->switch_pro);
  unlock_context(context);

  if (!applied) {
    unlock_lifetime(context);
    return STATUS_INVALID_PARAMETER;
  }

  if (is_steam_controller(slot->selected_profile)) {
    // A streaming client sends an input state plus a gyro and an accelerometer
    // sample per controller packet (Moonlight: three IOCTLs within a millisecond,
    // then nothing until the next 15 ms BLE interval). Submitting a full report
    // for each produced three reports in a burst and a ~12 ms hole, whereas the
    // wired unit streams one report every 4 ms with the IMU folded in. The
    // sample is folded into the state here; the keep-alive worker (4 ms) carries it in
    // the next scheduled report, so the wire cadence stays even. Steam's stick
    // "full circle" calibration step stalled over the stream and passed against
    // the probe at the same rate and value cadence; the burst timing was the
    // one stream property left (2026-10-08, probe --burst stages it).
    lock_context(context);
    const bool need_immediate_submit =
        context->sc26_keepalive_timer == nullptr || !context->sc26_timer_running;
    unlock_context(context);
    if (need_immediate_submit) {
      // No worker to carry the sample (the timer or its event could not be created, or
      // no state report has started the cadence yet): send it now rather than leave the
      // IMU frozen until the next input state change.
      status = submit_profile_report(context, *slot);
      unlock_lifetime(context);
      return status;
    }
    unlock_lifetime(context);
    return STATUS_SUCCESS;
  }

  status = submit_profile_report(context, *slot);
  unlock_lifetime(context);
  return status;
}

[[nodiscard]] NTSTATUS submit_battery_state(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::battery_state_request &request) noexcept {
  controller_slot *slot = nullptr;
  lock_lifetime(context);
  NTSTATUS status = begin_state_update(context, owner, request.controller_id, &slot);
  if (!NT_SUCCESS(status)) {
    unlock_lifetime(context);
    return status;
  }

  lock_context(context);
  const bool applied =
    slot->selected_profile == lvg::profile::dualshock_4
      ? lvg::driver::apply_ds4_battery(request, &slot->ds4)
      : slot->selected_profile == lvg::profile::dualsense
          ? lvg::driver::apply_ds5_battery(request, &slot->ds5)
          : is_steam_controller(slot->selected_profile)
              ? lvg::driver::apply_sc26_battery(request, &slot->sc26)
              : lvg::driver::apply_switch_battery(request, &slot->switch_pro);
  const bool steam = is_steam_controller(slot->selected_profile);
  const lvg::driver::sc26_battery_report battery_report =
    steam ? lvg::driver::encode_sc26_battery(slot->sc26) : lvg::driver::sc26_battery_report {};
  // Same rule as the keep-alive tick: a battery aside only goes out while someone
  // reads. Queued for a reader that may never come, it took a transition-ring slot
  // and a readiness round trip when Steam reopened the device. Without a reader the
  // period is cleared so the first ready tick carries the fresh value.
  const bool steam_reader = steam && slot->pump.ready();
  if (steam) {
    // The client's own update restarts the keep-alive's 3.5 s battery period.
    slot->sc26.last_battery_us = steam_reader ? now_us() : 0;
  }
  unlock_context(context);

  if (!applied) {
    unlock_lifetime(context);
    return STATUS_INVALID_PARAMETER;
  }

  if (steam) {
    // The Steam Controller carries battery in its own report rather than in
    // the state report. It goes out in order and in number like a transition
    // but must not discard a pending state snapshot (a transition clears the
    // latest continuous report), so it travels as an aside, like the 0x44 ack.
    if (!steam_reader) {
      unlock_lifetime(context);
      return STATUS_SUCCESS;
    }
    status = pump_report(context, *slot, &battery_report, sizeof(battery_report),
                         lvg::driver::k_sc26_battery_report_id,
                         lvg::driver::report_kind::aside);
    unlock_lifetime(context);
    return status;
  }

  status = submit_profile_report(context, *slot);
  unlock_lifetime(context);
  return status;
}

[[nodiscard]] NTSTATUS submit_input_state(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::input_state_request &request) noexcept {
  if (request.controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }
  if (request.reserved != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  auto &slot = context->controllers[request.controller_id];
  lock_lifetime(context);
  lock_context(context);
  if (slot.state == slot_state::empty || !is_owned_by(slot, owner) || context->stopping ||
      slot.state != slot_state::active || slot.vhf == nullptr) {
    const NTSTATUS inactive_status = inactive_controller_status(slot, owner);
    unlock_context(context);
    unlock_lifetime(context);
    return inactive_status;
  }
  if (is_playstation(slot.selected_profile)) {
    slot.last_input = request;
    slot.have_last_input = true;
    using namespace lvg::driver;

    const auto ps_kind =
      slot.pump.classify(request.buttons, request.left_trigger, request.right_trigger);
    ds4_input_report ds4_report {};
    ds5_input_report ds5_report {};
    const void *ps_data = nullptr;
    ULONG ps_length = 0;
    UCHAR ps_report_id = 0;
    if (slot.selected_profile == lvg::profile::dualshock_4) {
      ds4_report = encode_ds4_input(request, &slot.ds4, now_us());
      ps_data = &ds4_report;
      ps_length = sizeof(ds4_report);
      ps_report_id = k_ds4_input_report_id;
    } else {
      ds5_report = encode_ds5_input(request, &slot.ds5, now_us());
      ps_data = &ds5_report;
      ps_length = sizeof(ds5_report);
      ps_report_id = k_ds5_input_report_id;
    }
    unlock_context(context);
    const NTSTATUS ps_status =
      pump_report(context, slot, ps_data, ps_length, ps_report_id, ps_kind);
    unlock_lifetime(context);
    return ps_status;
  }

  if (is_steam_controller(slot.selected_profile)) {
    slot.last_input = request;
    slot.have_last_input = true;
    lvg::driver::sc26_tick(&slot.sc26, now_us());
    const lvg::driver::sc26_input_report sc26_report =
      lvg::driver::encode_sc26_input(request, &slot.sc26);
    // Classify on the encoded button word: the trigger-click bits (set at >= 0xF0),
    // pad touch, grip and stick-touch latches only exist there, and an edge on any
    // of them must travel as a transition rather than be overwritten by the next
    // continuous snapshot while VHF has no read pending. Stick touch derived from
    // deflection is left out (classify_buttons): it is not an edge the client sent.
    const auto sc26_kind = slot.pump.classify(
      lvg::sc26_usb::classify_buttons(slot.sc26.device, sc26_report.buttons),
      request.left_trigger, request.right_trigger);
    // First input state of a Steam Controller: start the keep-alive cadence.
    const bool start_keepalive =
      context->sc26_keepalive_timer != nullptr && !context->sc26_timer_running;
    if (start_keepalive) {
      context->sc26_timer_running = true;
    }
    VHFHANDLE vhf = nullptr;
    // The report that starts the cadence is its first one and goes out now: the
    // worker is claimed above but not started yet, and if it cannot be started
    // nothing else would send a report held for its tick.
    const NTSTATUS queued = pump_report_locked(context, slot, &sc26_report, sizeof(sc26_report),
                                               lvg::driver::k_sc26_input_report_id, sc26_kind,
                                               &vhf, true, start_keepalive);
    unlock_context(context);
    if (start_keepalive) {
      // Started outside the lock: the worker takes state_lock on every tick.
      start_sc26_keepalive(context);
    }
    NTSTATUS sc26_status = queued;
    if (NT_SUCCESS(queued) && vhf != nullptr) {
      sc26_status = submit_taken(context, slot, vhf);
    }
    unlock_lifetime(context);
    return sc26_status;
  }

  if (slot.selected_profile == lvg::profile::switch_pro) {
    slot.last_input = request;
    slot.have_last_input = true;
    const lvg::driver::switch_input_report switch_report =
      lvg::driver::encode_switch_input(request, &slot.switch_pro);
    const auto switch_kind =
      slot.pump.classify(request.buttons, request.left_trigger, request.right_trigger);
    unlock_context(context);
    const NTSTATUS switch_status =
      pump_report(context, slot, &switch_report, sizeof(switch_report),
                  lvg::driver::k_switch_input_report_id, switch_kind);
    unlock_lifetime(context);
    return switch_status;
  }

  if (is_xbox(slot.selected_profile)) {
    // Kept for IOCTL_HID_GET_INPUT_REPORT, which answers from the last state.
    slot.last_input = request;
    slot.have_last_input = true;
    // The two reports differ only in length, so the shorter one is built from
    // the same encoder and both travel the same path.
    lvg::driver::xbox_series_input_report xbox_report {};
    ULONG xbox_length = 0;
    if (slot.selected_profile == lvg::profile::xbox_one) {
      const lvg::driver::xbox_one_input_report one = lvg::driver::encode_xbox_one_input(request);
      std::memcpy(&xbox_report, &one, sizeof(one));
      xbox_length = sizeof(one);
    } else {
      xbox_report = lvg::driver::encode_xbox_series_input(request);
      xbox_length = sizeof(xbox_report);
    }
    const auto xbox_kind =
      slot.pump.classify(request.buttons, request.left_trigger, request.right_trigger);
    unlock_context(context);
    const NTSTATUS xbox_status =
      pump_report(context, slot, &xbox_report, xbox_length,
                  lvg::driver::k_xbox_series_input_report_id, xbox_kind);
    unlock_lifetime(context);
    return xbox_status;
  }

  if (slot.selected_profile != lvg::profile::generic_hid &&
      slot.selected_profile != lvg::profile::generic_pid) {
    unlock_context(context);
    unlock_lifetime(context);
    return STATUS_NOT_SUPPORTED;
  }

  slot.last_input = request;
  slot.have_last_input = true;
  const generic_input_report report = encode_generic_input(request);
  const auto kind =
    slot.pump.classify(request.buttons, request.left_trigger, request.right_trigger);
  unlock_context(context);

  const NTSTATUS status = pump_report(context, slot, &report, sizeof(report),
                                      k_generic_input_report_id, kind);
  unlock_lifetime(context);
  return status;
}

// The device-wide half of ioctl_query_info, the same for both request shapes.
void fill_query_info(lvg::query_info_response *const output) noexcept {
  *output = {};
  output->header.size = sizeof(*output);
  output->header.version = lvg::k_protocol_version;
  output->minimum_protocol_version = lvg::k_protocol_version;
  output->maximum_protocol_version = lvg::k_protocol_version;
  output->available_profiles = lvg::driver::available_profiles();
  // Advertised device-wide; a profile without a touchpad, motion
  // sensors, or a battery answers those IOCTLs with STATUS_NOT_SUPPORTED.
  output->available_features = lvg::feature_input_state | lvg::feature_feedback |
                               lvg::feature_touch | lvg::feature_motion |
                               lvg::feature_battery |
                               lvg::feature_hid_feature_reports;
  output->maximum_controllers = lvg::k_max_controllers;
}

// What this slot has had to discard since it was created, saturated to the
// wire's u8 fields. Caller holds state_lock: every source is written under it.
[[nodiscard]] lvg::feedback_counters feedback_counters_of(const controller_slot &slot) noexcept {
  lvg::feedback_counters counters {};
  counters.haptic_evicted = lvg::saturate_counter(slot.haptic_evicted);
  counters.settings_evicted = lvg::saturate_counter(slot.settings_evicted);
  counters.transitions_dropped = lvg::saturate_counter(slot.pump.dropped_transitions());
  counters.unknown_commands = lvg::saturate_counter(slot.sc26.features.unknown_commands);
  return counters;
}

// ioctl_query_info with a controller_id_request: the device-wide answer plus
// the slot's feedback_counters. The slot only has to exist and belong to the
// caller; a stopping slot still reports what it dropped, and reset_slot zeroes
// the counters once it is released.
[[nodiscard]] NTSTATUS query_controller_info(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::controller_id_request &request,
  lvg::query_info_response *const output) noexcept {
  if (request.controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }

  auto &slot = context->controllers[request.controller_id];
  fill_query_info(output);
  lock_context(context);
  NTSTATUS status = STATUS_SUCCESS;
  // The same ladder as poll_feedback: emptiness first, then ownership.
  if (slot.state == slot_state::empty) {
    status = STATUS_NOT_FOUND;
  } else if (!is_owned_by(slot, owner)) {
    status = STATUS_ACCESS_DENIED;
  } else {
    output->counters = feedback_counters_of(slot);
  }
  unlock_context(context);
  return status;
}

// ioctl_set_steam_controller_attributes: the real controller's firmware
// attributes for a Steam Controller slot, applied straight into its feature
// state so Steam's next GET_ATTRIBUTES_VALUES / GET_DEVICE_INFO read them;
// nothing goes on the wire here. The slot only has to exist and belong to the
// caller (the same ladder as the counters query, so a host may send them as
// soon as create_controller returns), and must run the Steam Controller
// profile: another profile has no control channel to answer with them, which
// is STATUS_NOT_SUPPORTED like a touch submit on an Xbox pad, never
// STATUS_INVALID_DEVICE_REQUEST, which is what a driver built before this
// IOCTL answers and the client reads as a protocol generation. create_controller
// resets the feature state, so the attributes are per slot creation.
[[nodiscard]] NTSTATUS set_steam_controller_attributes(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::steam_controller_attributes_request &request) noexcept {
  if (request.controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }

  auto &slot = context->controllers[request.controller_id];
  lock_context(context);
  NTSTATUS status = STATUS_SUCCESS;
  if (slot.state == slot_state::empty) {
    status = STATUS_NOT_FOUND;
  } else if (!is_owned_by(slot, owner)) {
    status = STATUS_ACCESS_DENIED;
  } else if (!is_steam_controller(slot.selected_profile)) {
    status = STATUS_NOT_SUPPORTED;
  } else {
    lvg::driver::apply_sc26_attributes(request, &slot.sc26);
  }
  unlock_context(context);
  return status;
}

// `request` must not alias `output` (the IOCTL path passes a copy): every
// field of the request is read before and after the event is stored.
[[nodiscard]] NTSTATUS poll_feedback(
  device_context *const context,
  const WDFFILEOBJECT owner,
  const lvg::controller_id_request &request,
  lvg::feedback_event *const output) noexcept {
  if (request.controller_id >= lvg::k_max_controllers) {
    return STATUS_INVALID_PARAMETER;
  }

  auto &slot = context->controllers[request.controller_id];
  lock_context(context);
  NTSTATUS status = STATUS_SUCCESS;
  // As in destroy_controller: a slot the client never created has no owner, so
  // test emptiness first or the caller is told it belongs to someone else.
  if (slot.state == slot_state::empty) {
    status = STATUS_NOT_FOUND;
  } else if (!is_owned_by(slot, owner)) {
    status = STATUS_ACCESS_DENIED;
  } else if (slot.state != slot_state::active) {
    status = inactive_controller_status(slot, owner);
  } else if (slot.settings_count != 0) {
    *output = slot.settings_queue[slot.settings_head];
    slot.settings_head = static_cast<std::uint8_t>((slot.settings_head + 1) % k_settings_queue_capacity);
    --slot.settings_count;
  } else if (slot.haptic_count != 0) {
    *output = slot.haptic_queue[slot.haptic_head];
    slot.haptic_head = static_cast<std::uint8_t>((slot.haptic_head + 1) % k_haptic_queue_capacity);
    --slot.haptic_count;
  } else if (!slot.feedback_pending) {
    status = STATUS_NO_MORE_ENTRIES;
  } else {
    *output = slot.feedback;
    slot.feedback_pending = false;
  }
  unlock_context(context);
  return status;
}

// Copies a PID output report out of the transfer packet. HID pads the buffer
// to the report's declared length, so a longer buffer is normal; a shorter one
// means the report is not the one the descriptor declared.
template<class report_t>
[[nodiscard]] bool read_pid_report(const PHID_XFER_PACKET transfer, report_t *const out) noexcept {
  if (transfer->reportBuffer == nullptr || transfer->reportBufferLen < sizeof(report_t)) {
    return false;
  }
  std::memcpy(out, transfer->reportBuffer, sizeof(report_t));
  return out->report_id == transfer->reportId;
}

// Applies one PID output report. The caller owns state_lock.
[[nodiscard]] NTSTATUS apply_pid_output(
  controller_slot *const slot,
  const PHID_XFER_PACKET transfer) noexcept {
  using namespace lvg::driver;

  bool handled = false;
  switch (transfer->reportId) {
    case k_pid_set_effect_report_id: {
      pid_set_effect_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.set_effect(report);
      break;
    }
    case k_pid_set_envelope_report_id: {
      pid_set_envelope_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.set_envelope(report);
      break;
    }
    case k_pid_set_condition_report_id: {
      pid_set_condition_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.set_condition(report);
      break;
    }
    case k_pid_set_periodic_report_id: {
      pid_set_periodic_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.set_periodic(report);
      break;
    }
    case k_pid_set_constant_force_report_id: {
      pid_set_constant_force_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.set_constant_force(report);
      break;
    }
    case k_pid_set_ramp_force_report_id: {
      pid_set_ramp_force_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.set_ramp_force(report);
      break;
    }
    case k_pid_effect_operation_report_id: {
      pid_effect_operation_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.effect_operation(report);
      break;
    }
    case k_pid_block_free_report_id: {
      pid_block_free_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.block_free(report);
      break;
    }
    case k_pid_device_control_report_id: {
      pid_device_control_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.device_control(report);
      break;
    }
    case k_pid_device_gain_report_id: {
      pid_device_gain_report report {};
      handled = read_pid_report(transfer, &report) && slot->pid.device_gain(report);
      break;
    }
    default:
      return STATUS_INVALID_DEVICE_REQUEST;
  }

  return handled ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

// Publishes the engine's current rumble as a feedback event when it changed.
// The caller owns state_lock.
void publish_pid_rumble(controller_slot *const slot) noexcept {
  const pid_rumble_t rumble = slot->pid.rumble();
  if (slot->pid_rumble_valid &&
      rumble.low_frequency == slot->pid_rumble.low_frequency &&
      rumble.high_frequency == slot->pid_rumble.high_frequency) {
    return;
  }

  slot->pid_rumble = rumble;
  slot->pid_rumble_valid = true;

  // Built here rather than through encode_generic_feedback so the event is
  // tagged rumble-only: a PID effect carries no colour, and forwarding a black
  // LED would switch off the light on the client's real controller.
  lvg::feedback_event event {};
  event.header.size = sizeof(event);
  event.header.version = lvg::k_protocol_version;
  event.controller_id = slot->controller_id;
  event.type = lvg::feedback_type::generic_rumble;
  const lvg::generic_rumble_rgb_feedback payload {
    rumble.low_frequency,
    rumble.high_frequency,
    0, 0, 0, 0};
  event.payload_size = sizeof(payload);
  std::memcpy(event.payload, &payload, sizeof(payload));

  slot->feedback = event;
  slot->feedback_pending = true;
}

// Applies an Xbox rumble write. The caller owns state_lock.
[[nodiscard]] NTSTATUS apply_xbox_output(
  controller_slot *const slot,
  const PHID_XFER_PACKET transfer) noexcept {
  using namespace lvg::driver;

  if (transfer->reportId != k_xbox_series_output_report_id ||
      transfer->reportBuffer == nullptr ||
      transfer->reportBufferLen < sizeof(xbox_series_output_report)) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }

  xbox_series_output_report output {};
  std::memcpy(&output, transfer->reportBuffer, sizeof(output));

  lvg::xbox_rumble_feedback rumble {};
  if (!decode_xbox_series_output(output, &rumble)) {
    return STATUS_INVALID_PARAMETER;
  }

  slot->feedback = encode_xbox_series_feedback(slot->controller_id, rumble);
  slot->feedback_pending = true;  // Coalesce to the current actuator state.
  return STATUS_SUCCESS;
}

void evt_vhf_write_report(
  PVOID vhf_client_context,
  VHFOPERATIONHANDLE operation_handle,
  PVOID,
  PHID_XFER_PACKET transfer) {
  using namespace lvg::driver;

  auto *const slot = static_cast<controller_slot *>(vhf_client_context);
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  if (slot != nullptr && slot->parent != nullptr && transfer != nullptr) {
    auto *const context = slot->parent;
    bool arm_pid_tick = false;
    std::uint8_t sc26_ack[6] {};
    std::size_t sc26_ack_size = 0;
    bool sc26_send_ack = false;
    switch_usb_reply switch_usb_reply_pkt {};
    bool switch_queued_reply = false;
    bool switch_send_priority = false;
    VHFHANDLE vhf_for_aside = nullptr;

    lock_context(context);
    if (!accepts_vhf_callbacks(*slot)) {
      status = STATUS_DEVICE_NOT_READY;
    } else {
      const auto profile = slot->selected_profile;
      const bool ff_enabled = slot->force_feedback;

      if (is_steam_controller(profile)) {
        lvg::feedback_event event {};
        if (transfer->reportBuffer != nullptr &&
            apply_sc26_output(transfer->reportBuffer, transfer->reportBufferLen,
            slot->controller_id, &slot->sc26, &event)) {
          // Preserve explicit actuator stops under backpressure. Ordinary repeated
          // effects remain ordered; an equivalent newer stop moves to the tail.
          // Cannot refuse at the production capacity (see the static_assert): the
          // ring always has an evictable ordinary effect when every stop is pending.
          std::ignore = enqueue_haptic(slot->haptic_queue, slot->haptic_head,
                                       slot->haptic_count, event, &slot->haptic_evicted);
          sc26_ack_size = lvg::sc26_usb::encode_haptic_ack(transfer->reportBuffer, transfer->reportBufferLen,
                                                           sc26_ack, sizeof(sc26_ack));
          sc26_send_ack = sc26_ack_size != 0 && slot->vhf != nullptr;
          vhf_for_aside = slot->vhf;
          status = STATUS_SUCCESS;
        } else if (transfer->reportBuffer != nullptr && transfer->reportBufferLen > 0 &&
                   transfer->reportBuffer[0] > lvg::sc26_usb::haptic_script_id &&
                   lvg::sc26_usb::is_output_report(transfer->reportBuffer[0])) {
          // One of the 0x86..0x89 reports the real descriptor declares (purpose
          // unknown, never seen): nothing to forward, but refusing them would
          // make Steam log write failures.
          status = STATUS_SUCCESS;
        } else {
          status = STATUS_INVALID_PARAMETER;
        }
      } else if (profile == lvg::profile::switch_pro) {
        // Rumble rides along with the subcommand reports as well as arriving on
        // its own, so decode it before deciding what to answer.
        lvg::playstation_output_feedback rumble {};
        if (transfer->reportBuffer != nullptr &&
            decode_switch_rumble(transfer->reportBuffer, transfer->reportBufferLen, &rumble)) {
          slot->feedback = encode_playstation_feedback(slot->controller_id, rumble);
          slot->feedback_pending = true;
        }

        if (transfer->reportId == k_switch_usb_command_id) {
          if (handle_switch_usb_command(transfer->reportBuffer, transfer->reportBufferLen,
              &slot->switch_pro, &switch_usb_reply_pkt) != 0) {
            switch_queued_reply = slot->pump.enqueue(&switch_usb_reply_pkt, sizeof(switch_usb_reply_pkt),
                                                     k_switch_usb_reply_id, report_kind::priority);
          }
        } else if (transfer->reportId == k_switch_rumble_subcommand_id) {
          // Queue both replies under the state lock, so a concurrent input
          // update cannot put stale state behind the mode acknowledgement.
          switch_queued_reply = queue_switch_subcommand_reply(transfer->reportBuffer, transfer->reportBufferLen,
                                                              slot->last_input, &slot->switch_pro, slot->pump);
        }
        switch_send_priority = switch_queued_reply && slot->vhf != nullptr;
        vhf_for_aside = slot->vhf;
        status = STATUS_SUCCESS;
      } else if (is_playstation(profile)) {
        lvg::playstation_output_feedback feedback = slot->playstation_feedback;
        bool decoded = false;

        if (profile == lvg::profile::dualshock_4) {
          ds4_output_report output {};
          if (transfer->reportBuffer != nullptr &&
              transfer->reportBufferLen >= sizeof(output)) {
            std::memcpy(&output, transfer->reportBuffer, sizeof(output));
            decoded = apply_ds4_output(output, &feedback);
          }
        } else if (transfer->reportBuffer != nullptr && transfer->reportBufferLen > 0) {
          ds5_output_report output {};
          const auto *const data = transfer->reportBuffer;
          const auto length = transfer->reportBufferLen;
          if (data[0] == k_ds5_output_report_id && length >= sizeof(output)) {
            std::memcpy(&output, data, sizeof(output));
            decoded = apply_ds5_output(output, &feedback);
          } else if (data[0] == k_ds5_output_report_id_bt &&
                     length >= 3 + sizeof(output) - 1) {
            // libScePad writes report 0x31 when HID advertises a Bluetooth-sized
            // output. The common payload starts after id, seq, and tag 0x10.
            output.report_id = k_ds5_output_report_id;
            std::memcpy(reinterpret_cast<std::uint8_t *>(&output) + 1, data + 3,
                        sizeof(output) - 1);
            decoded = apply_ds5_output(output, &feedback);
          }
        }

        if (!decoded) {
          status = STATUS_INVALID_PARAMETER;
        } else {
          slot->playstation_feedback = feedback;
          slot->feedback = encode_playstation_feedback(slot->controller_id, feedback);
          slot->feedback_pending = true;  // Coalesce to the current actuator state.
          status = STATUS_SUCCESS;
        }
      } else if (is_xbox(profile)) {
        status = apply_xbox_output(slot, transfer);
      } else if (ff_enabled && transfer->reportId != k_generic_output_report_id) {
        status = apply_pid_output(slot, transfer);
        if (NT_SUCCESS(status)) {
          publish_pid_rumble(slot);
          arm_pid_tick = slot->pid.needs_tick();
        }
      } else if (transfer->reportId == k_generic_output_report_id &&
                 transfer->reportBuffer != nullptr &&
                 transfer->reportBufferLen >= sizeof(generic_output_report)) {
        generic_output_report output {};
        std::memcpy(&output, transfer->reportBuffer, sizeof(output));
        if (output.report_id != k_generic_output_report_id) {
          status = STATUS_INVALID_PARAMETER;
        } else if (profile == lvg::profile::generic_hid ||
                   profile == lvg::profile::generic_pid) {
          slot->feedback = encode_generic_feedback(slot->controller_id, output);
          slot->feedback_pending = true;  // Coalesce to the current controller state.
          status = STATUS_SUCCESS;
        } else {
          status = STATUS_INVALID_DEVICE_REQUEST;
        }
      }
    }
    unlock_context(context);

    static_cast<void>(vhf_for_aside);

    // The unit answers a stop pulse on the input pipe. Submitting from inside
    // the callback is safe without the lifetime gate (see the Switch reply
    // below). An aside: ordered after any button change already waiting, but
    // it must not discard the pending state snapshot the way a transition does.
    if (sc26_send_ack) {
      std::ignore = pump_report(context, *slot, sc26_ack, static_cast<ULONG>(sc26_ack_size),
                                lvg::sc26_usb::haptic_ack_report_id,
                                report_kind::aside);
    }

    // This controller answers commands on the input pipe, so a reply is a read
    // report rather than an operation result. Submitting it from inside the
    // callback is safe without the lifetime gate: VhfDelete waits for this
    // callback to return, so the handle cannot go away underneath it, and
    // taking the gate here would deadlock against that wait.
    if (switch_send_priority) {
      // A host blocked on a handshake reply is not streaming yet, so this goes
      // ahead of any controller state already waiting.
      std::ignore = pump_report(context, *slot, nullptr, 0, 0, report_kind::priority);
    }

    // Started outside the lock: the tick callback takes state_lock itself.
    if (arm_pid_tick && context->pid_timer != nullptr) {
      WdfTimerStart(context->pid_timer, WDF_REL_TIMEOUT_IN_MS(k_pid_tick_ms));
    }
  }

  if (operation_handle != nullptr) {
    VhfAsyncOperationComplete(operation_handle, status);
  }
}

// DirectInput allocates an effect block by writing Create New Effect and then
// reading PID Block Load; it sizes its effect list from PID Pool.
void evt_vhf_get_feature(
  PVOID vhf_client_context,
  VHFOPERATIONHANDLE operation_handle,
  PVOID,
  PHID_XFER_PACKET transfer) {
  using namespace lvg::driver;

  auto *const slot = static_cast<controller_slot *>(vhf_client_context);
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  if (slot != nullptr && slot->parent != nullptr && transfer != nullptr && transfer->reportBuffer != nullptr) {
    auto *const context = slot->parent;
    lock_context(context);
    if (!accepts_vhf_callbacks(*slot)) {
      status = STATUS_DEVICE_NOT_READY;
      unlock_context(context);
      if (operation_handle != nullptr) {
        VhfAsyncOperationComplete(operation_handle, status);
      }
      return;
    }
    const auto profile = slot->selected_profile;
    const bool ff_enabled = slot->force_feedback;

    if (is_steam_controller(profile)) {
      const std::size_t written = fill_sc26_feature(transfer->reportId, transfer->reportBuffer,
                                                    transfer->reportBufferLen, slot->sc26);
      status = written != 0 ? STATUS_SUCCESS
        : transfer->reportId == k_sc26_features_report_id ? STATUS_BUFFER_TOO_SMALL
        : STATUS_INVALID_DEVICE_REQUEST;
    } else if (is_playstation(profile)) {
      const std::size_t written =
        profile == lvg::profile::dualshock_4
        ? fill_ds4_feature(transfer->reportId, transfer->reportBuffer, transfer->reportBufferLen, slot->ds4.features)
        : fill_ds5_feature(transfer->reportId, transfer->reportBuffer, transfer->reportBufferLen, slot->ds5.features);
      status = written != 0 ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST;
    } else if (ff_enabled) {
      switch (transfer->reportId) {
        case k_pid_block_load_report_id: {
          const pid_block_load_report report = slot->pid.block_load();
          if (transfer->reportBufferLen >= sizeof(report)) {
            std::memcpy(transfer->reportBuffer, &report, sizeof(report));
            status = STATUS_SUCCESS;
          } else {
            status = STATUS_BUFFER_TOO_SMALL;
          }
          break;
        }
        case k_pid_pool_report_id: {
          const pid_pool_report report = slot->pid.pool();
          if (transfer->reportBufferLen >= sizeof(report)) {
            std::memcpy(transfer->reportBuffer, &report, sizeof(report));
            status = STATUS_SUCCESS;
          } else {
            status = STATUS_BUFFER_TOO_SMALL;
          }
          break;
        }
        case k_pid_state_report_id: {
          const pid_state_report report = slot->pid.state();
          if (transfer->reportBufferLen >= sizeof(report)) {
            std::memcpy(transfer->reportBuffer, &report, sizeof(report));
            status = STATUS_SUCCESS;
          } else {
            status = STATUS_BUFFER_TOO_SMALL;
          }
          break;
        }
        default:
          status = STATUS_INVALID_DEVICE_REQUEST;
          break;
      }
    }
    unlock_context(context);
  }

  if (operation_handle != nullptr) {
    VhfAsyncOperationComplete(operation_handle, status);
  }
}

void evt_vhf_set_feature(
  PVOID vhf_client_context,
  VHFOPERATIONHANDLE operation_handle,
  PVOID,
  PHID_XFER_PACKET transfer) {
  using namespace lvg::driver;

  auto *const slot = static_cast<controller_slot *>(vhf_client_context);
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  if (slot != nullptr && slot->parent != nullptr && transfer != nullptr) {
    auto *const context = slot->parent;
    lock_context(context);
    if (!accepts_vhf_callbacks(*slot)) {
      status = STATUS_DEVICE_NOT_READY;
    } else {
      const auto profile = slot->selected_profile;
      const bool ff_enabled = slot->force_feedback;

      if (is_steam_controller(profile)) {
        const bool accepted = set_sc26_feature(transfer->reportId, transfer->reportBuffer,
                                               transfer->reportBufferLen, &slot->sc26);
        status = accepted ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        if (accepted && transfer->reportId == k_sc26_features_report_id) {
          // A settings write also goes to the client, whole and in order, so a
          // real controller behind it runs with Steam's settings.
          lvg::feedback_event events[k_settings_events_per_write] {};
          const std::size_t n = apply_sc26_settings(transfer->reportBuffer, transfer->reportBufferLen,
                                                    slot->controller_id, events, k_settings_events_per_write);
          for (std::size_t i = 0; i < n; ++i) {
            enqueue_settings(slot->settings_queue, slot->settings_head,
                             slot->settings_count, events[i], slot->settings_evicted);
          }
        }
      } else if (is_playstation(profile)) {
        const bool accepted = profile == lvg::profile::dualshock_4
          ? lvg::ds4_usb::set_feature(transfer->reportId, transfer->reportBuffer,
                                      transfer->reportBufferLen, slot->ds4.features)
          : lvg::ds5_usb::set_feature(transfer->reportId, transfer->reportBuffer,
                                      transfer->reportBufferLen, slot->ds5.features);
        status = accepted ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST;
      } else if (ff_enabled && transfer->reportId == k_pid_create_new_effect_report_id) {
        pid_create_new_effect_report report {};
        if (!read_pid_report(transfer, &report)) {
          status = STATUS_INVALID_PARAMETER;
        } else {
          // A full pool is a normal answer, not a transport failure: the host
          // learns about it by reading Block Load next.
          static_cast<void>(slot->pid.create_new_effect(report));
          status = STATUS_SUCCESS;
        }
      }
    }
    unlock_context(context);
  }

  if (operation_handle != nullptr) {
    VhfAsyncOperationComplete(operation_handle, status);
  }
}

// Advances every playing effect and stops itself once nothing is playing, so an
// idle device does not keep a 100 Hz timer alive.
void evt_pid_tick(WDFTIMER timer) {
  auto *const context = get_device_context(
    reinterpret_cast<WDFDEVICE>(WdfTimerGetParentObject(timer)));
  if (context == nullptr) {
    return;
  }

  bool still_playing = false;
  lock_context(context);
  for (auto &slot : context->controllers) {
    if (slot.state != slot_state::active || !slot.force_feedback) {
      continue;
    }
    slot.pid.advance(static_cast<std::uint32_t>(k_pid_tick_ms));
    publish_pid_rumble(&slot);
    still_playing = still_playing || slot.pid.needs_tick();
  }
  const bool stopping = context->stopping;
  unlock_context(context);

  if (!still_playing || stopping) {
    // A timer may stop itself; passing FALSE keeps this from waiting on the
    // callback it is already running inside.
    WdfTimerStop(timer, FALSE);
    if (stopping) {
      return;
    }
    // A write callback may have started an effect (and the timer) between the
    // unlock above and the stop; the stop just dequeued that start. Look again.
    bool restarted = false;
    lock_context(context);
    for (auto &slot : context->controllers) {
      restarted = restarted ||
        (slot.state == slot_state::active && slot.force_feedback && slot.pid.needs_tick());
    }
    unlock_context(context);
    if (restarted) {
      WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(k_pid_tick_ms));
    }
  }
}

// Capture each keep-alive under state_lock, including its VHF handle and
// in-flight reference. A slot must not be destroyed/reused between selection
// and submission; callbacks cannot take lifetime_gate because VhfDelete waits
// for them while holding that gate.
bool sc26_keepalive_tick(device_context *const context) noexcept {
  struct pending_submit {
    controller_slot *slot;
    VHFHANDLE vhf;
  } pending[lvg::k_max_controllers] {};
  std::size_t count = 0;
  bool any_active = false;
  bool any_ready = false;
  lock_context(context);
  const std::uint64_t now = now_us();
  if (!context->stopping) {
    for (auto &slot : context->controllers) {
      if (slot.state != slot_state::active || !is_steam_controller(slot.selected_profile) ||
          slot.vhf == nullptr || !slot.have_last_input) {
        continue;
      }
      any_active = true;
      if (!slot.pump.ready()) {
        // VHF has no read pending (Steam closed the handle, or the HID child is
        // still starting): an encode would only overwrite the latest snapshot the
        // readiness callback drains later. Move the cadence clock so the first
        // resend after the reader returns is due a tick later, not at once. A
        // state report that was due is owed: the readiness callback or the next
        // update may send what is queued without waiting for another tick.
        if (now >= slot.sc26.last_report_us && now - slot.sc26.last_report_us >= k_sc26_resend_after_us) {
          slot.sc26_report_owed = true;
        }
        slot.sc26.last_report_us = now;
        continue;
      }
      any_ready = true;
      // Battery goes out unprompted like the real unit's, as an aside so a
      // pending state snapshot is kept. Only while someone reads: queued asides
      // would otherwise pile up in the transition ring for a reader that may
      // never come.
      const bool battery_due = now >= slot.sc26.last_battery_us &&
                               now - slot.sc26.last_battery_us >= k_sc26_battery_period_us;
      if (battery_due) {
        const auto battery = lvg::driver::encode_sc26_battery(slot.sc26);
        std::ignore = slot.pump.enqueue(&battery, sizeof(battery),
          lvg::driver::k_sc26_battery_report_id, lvg::driver::report_kind::aside);
        slot.sc26.last_battery_us = now;
      }
      const bool resend_due =
        now >= slot.sc26.last_report_us && now - slot.sc26.last_report_us >= k_sc26_resend_after_us;
      if (!resend_due && !battery_due) {
        continue;
      }
      // The tick's own snapshot is this tick's state report only when no edge
      // is queued. With one queued, the edge is the report (now, or owed
      // behind an aside), and a snapshot encoded here would only be left over
      // in the pump: the next lift would promote it as if it were a pad MOVE
      // (submit_touch_state), a repeated position and a lift one tick late. A
      // real update that arrived after the edge is in the pump already and
      // stays there.
      const bool snapshot_due = resend_due && !slot.pump.transition_queued();
      lvg::driver::sc26_input_report report {};
      if (snapshot_due) {
        lvg::driver::sc26_tick(&slot.sc26, now);
        report = lvg::driver::encode_sc26_input(slot.last_input, &slot.sc26);
      }
      auto &item = pending[count];
      // The tick arms the timer once below for every slot; no per-slot re-arm.
      // With a state report due the take is unrestricted: a button or touch
      // edge that waited for this tick goes first, the snapshot just encoded
      // otherwise. A battery-only tick leaves queued state reports alone.
      const auto status = pump_report_locked(context, slot,
        snapshot_due ? &report : nullptr, snapshot_due ? static_cast<ULONG>(sizeof(report)) : 0,
        lvg::driver::k_sc26_input_report_id, lvg::driver::report_kind::continuous,
        &item.vhf, false, resend_due);
      if (NT_SUCCESS(status) && resend_due &&
          (item.vhf == nullptr || slot.read_transfer.reportId != lvg::driver::k_sc26_input_report_id)) {
        // An aside was next in line, or an earlier submit is still inside VHF
        // and nothing could be taken. The state report follows on VHF's
        // readiness callback, or when that submit returns, instead of losing
        // this tick.
        slot.sc26_report_owed = true;
      }
      if (NT_SUCCESS(status) && item.vhf != nullptr) {
        item.slot = &slot;
        ++count;
      }
    }
  }
  if (!any_active) {
    context->sc26_timer_running = false;
  } else if (any_ready) {
    arm_sc26_keepalive(context);
  } else {
    // Nobody reads any Steam Controller: leave the timer unarmed rather than
    // waking every tick to find that out. evt_vhf_ready_for_next_report arms
    // it again when a read arrives.
    context->sc26_timer_parked = true;
  }
  unlock_context(context);
  for (std::size_t i = 0; i < count; ++i) {
    std::ignore = submit_taken(context, *pending[i].slot, pending[i].vhf);
  }
  return any_active;
}

// Caller holds state_lock. Schedule the earliest per-controller deadline:
// traffic from one controller must not postpone another controller's reports.
// Each controller is due k_sc26_tick_ms after its own last report, so the wire
// keeps the real unit's 4 ms cadence; the tick's lower k_sc26_resend_after_us
// threshold only tolerates an early wake. A controller that is already late
// fires the timer at once.
void arm_sc26_keepalive(device_context *const context) noexcept {
  if (context->sc26_keepalive_timer == nullptr || !context->sc26_timer_running) {
    return;
  }
  context->sc26_timer_parked = false;
  constexpr std::uint64_t tick_us = static_cast<std::uint64_t>(k_sc26_tick_ms) * 1000;
  const std::uint64_t now = now_us();
  std::uint64_t delay_us = tick_us;
  for (const auto &slot : context->controllers) {
    if (slot.state != slot_state::active || !is_steam_controller(slot.selected_profile) ||
        slot.vhf == nullptr || !slot.have_last_input) {
      continue;
    }
    const std::uint64_t elapsed = now >= slot.sc26.last_report_us ? now - slot.sc26.last_report_us : 0;
    const std::uint64_t remaining = elapsed >= tick_us ? 1 : tick_us - elapsed;
    delay_us = (std::min)(delay_us, remaining);
  }
  LARGE_INTEGER due {};
  due.QuadPart = -static_cast<LONGLONG>(delay_us) * 10;  // relative, 100 ns units
  SetWaitableTimer(context->sc26_keepalive_timer, &due, 0, nullptr, nullptr, FALSE);
}

DWORD WINAPI sc26_keepalive_thread(LPVOID parameter) {
  auto *const context = static_cast<device_context *>(parameter);
  const HANDLE waits[2] = {context->sc26_keepalive_stop, context->sc26_keepalive_timer};
  for (;;) {
    const DWORD signalled = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (signalled != WAIT_OBJECT_0 + 1) {
      break;  // the stop event, or a failed wait
    }
    if (!sc26_keepalive_tick(context)) {
      break;  // idle: no Steam Controller left
    }
  }
  CancelWaitableTimer(context->sc26_keepalive_timer);
  // However it left (idle, stop event, failed wait), the next input state
  // may start a new worker.
  lock_context(context);
  context->sc26_timer_running = false;
  unlock_context(context);
  return 0;
}

// Both run under lifetime_gate and outside state_lock, which serializes the
// thread handle between the submit path (start) and the stop paths.
void start_sc26_keepalive(device_context *const context) noexcept {
  if (context->sc26_keepalive_thread != nullptr) {
    // The previous worker left when its last controller went away; let it finish.
    WaitForSingleObject(context->sc26_keepalive_thread, INFINITE);
    CloseHandle(context->sc26_keepalive_thread);
    context->sc26_keepalive_thread = nullptr;
  }
  // The old worker clears this flag as it exits. Publish the new generation
  // only after joining it, so its final store cannot disable our re-arming.
  lock_context(context);
  context->sc26_timer_running = true;
  context->sc26_timer_parked = false;
  unlock_context(context);
  ResetEvent(context->sc26_keepalive_stop);
  LARGE_INTEGER first_due {};
  first_due.QuadPart = -static_cast<LONGLONG>(k_sc26_tick_ms) * 10000;  // relative, 100 ns units
  if (!SetWaitableTimer(context->sc26_keepalive_timer, &first_due, 0, nullptr, nullptr, FALSE)) {
    lock_context(context);
    context->sc26_timer_running = false;
    unlock_context(context);
    return;
  }
  const HANDLE thread = CreateThread(nullptr, 0, sc26_keepalive_thread, context, 0, nullptr);
  if (thread == nullptr) {
    CancelWaitableTimer(context->sc26_keepalive_timer);
    lock_context(context);
    context->sc26_timer_running = false;
    unlock_context(context);
    return;
  }
  // A 4 ms cadence should not queue behind the host's ordinary work.
  SetThreadPriority(thread, THREAD_PRIORITY_HIGHEST);
  context->sc26_keepalive_thread = thread;
}

void stop_sc26_keepalive(device_context *const context) noexcept {
  if (context->sc26_keepalive_stop != nullptr) {
    SetEvent(context->sc26_keepalive_stop);
  }
  if (context->sc26_keepalive_thread != nullptr) {
    WaitForSingleObject(context->sc26_keepalive_thread, INFINITE);
    CloseHandle(context->sc26_keepalive_thread);
    context->sc26_keepalive_thread = nullptr;
  }
  if (context->sc26_keepalive_timer != nullptr) {
    CancelWaitableTimer(context->sc26_keepalive_timer);
  }
}

// A host can ask for the current state instead of waiting for the next change.
// Answering from the last submitted state keeps that read consistent with what
// the stream has already reported.
void evt_vhf_get_input_report(
  PVOID vhf_client_context,
  VHFOPERATIONHANDLE operation_handle,
  PVOID,
  PHID_XFER_PACKET transfer) {
  using namespace lvg::driver;

  auto *const slot = static_cast<controller_slot *>(vhf_client_context);
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  if (slot != nullptr && slot->parent != nullptr && transfer != nullptr &&
      transfer->reportBuffer != nullptr) {
    auto *const context = slot->parent;
    lock_context(context);
    if (!accepts_vhf_callbacks(*slot)) {
      status = STATUS_DEVICE_NOT_READY;
    } else {
      // Buffer big enough for the largest report any profile produces.
      static_assert(sizeof(ds4_input_report) <= k_max_report_bytes, "ds4_input_report must fit the VHF report buffer");
      static_assert(sizeof(ds5_input_report) <= k_max_report_bytes, "ds5_input_report must fit the VHF report buffer");
      static_assert(sizeof(generic_input_report) <= k_max_report_bytes, "generic_input_report must fit the VHF report buffer");
      static_assert(sizeof(switch_input_report) <= k_max_report_bytes, "switch_input_report must fit the VHF report buffer");
      static_assert(sizeof(xbox_series_input_report) <= k_max_report_bytes, "xbox_series_input_report must fit the VHF report buffer");
      static_assert(sizeof(xbox_one_input_report) <= k_max_report_bytes, "xbox_one_input_report must fit the VHF report buffer");
      static_assert(sizeof(sc26_battery_report) <= k_max_report_bytes, "sc26_battery_report must fit the VHF report buffer");
      static_assert(sizeof(sc26_input_report) <= k_max_report_bytes, "sc26_input_report must fit the VHF report buffer");
      std::uint8_t buffer[k_max_report_bytes] {};
      std::size_t length = 0;
      std::uint8_t report_id = 0;

      switch (slot->selected_profile) {
        case lvg::profile::dualshock_4: {
          const ds4_input_report report = encode_ds4_input(slot->last_input, &slot->ds4, now_us());
          std::memcpy(buffer, &report, sizeof(report));
          length = sizeof(report);
          report_id = k_ds4_input_report_id;
          break;
        }
        case lvg::profile::dualsense: {
          const ds5_input_report report = encode_ds5_input(slot->last_input, &slot->ds5, now_us());
          std::memcpy(buffer, &report, sizeof(report));
          length = sizeof(report);
          report_id = k_ds5_input_report_id;
          break;
        }
        case lvg::profile::switch_pro: {
          const switch_input_report report =
            encode_switch_input(slot->last_input, &slot->switch_pro);
          std::memcpy(buffer, &report, sizeof(report));
          length = sizeof(report);
          report_id = k_switch_input_report_id;
          break;
        }
        case lvg::profile::xbox_series: {
          const xbox_series_input_report report = encode_xbox_series_input(slot->last_input);
          std::memcpy(buffer, &report, sizeof(report));
          length = sizeof(report);
          report_id = k_xbox_series_input_report_id;
          break;
        }
        case lvg::profile::xbox_one: {
          const xbox_one_input_report report = encode_xbox_one_input(slot->last_input);
          std::memcpy(buffer, &report, sizeof(report));
          length = sizeof(report);
          report_id = k_xbox_one_input_report_id;
          break;
        }
        case lvg::profile::steam_controller: {
          if (transfer->reportId == k_sc26_battery_report_id) {
            // The descriptor declares 0x43 as an input report too; answer it from
            // the current state instead of refusing the id.
            const sc26_battery_report report = encode_sc26_battery(slot->sc26);
            std::memcpy(buffer, &report, sizeof(report));
            length = sizeof(report);
            report_id = k_sc26_battery_report_id;
            break;
          }
          sc26_tick(&slot->sc26, now_us());
          const sc26_input_report report = encode_sc26_input(slot->last_input, &slot->sc26);
          std::memcpy(buffer, &report, sizeof(report));
          // Number it like the read stream does (stamp_sc26_sequence), not with the
          // encoder's own counter: an app mixing HidD_GetInputReport with reads
          // should see one consecutive sequence. Peek only; the next read stamps it.
          buffer[1] = slot->sc26_wire_sequence;
          length = sizeof(report);
          report_id = k_sc26_input_report_id;
          break;
        }
        default: {
          const generic_input_report report = encode_generic_input(slot->last_input);
          std::memcpy(buffer, &report, sizeof(report));
          length = sizeof(report);
          report_id = k_generic_input_report_id;
          break;
        }
      }

      // A request naming a different report is not one this device can answer.
      if (transfer->reportId != 0 && transfer->reportId != report_id) {
        status = STATUS_INVALID_DEVICE_REQUEST;
      } else if (transfer->reportBufferLen < length) {
        status = STATUS_BUFFER_TOO_SMALL;
      } else {
        std::memcpy(transfer->reportBuffer, buffer, length);
        status = STATUS_SUCCESS;
      }
    }
    unlock_context(context);
  }

  if (operation_handle != nullptr) {
    VhfAsyncOperationComplete(operation_handle, status);
  }
}

void evt_vhf_cleanup(PVOID) {
  // VhfDelete(..., TRUE) waits until this callback runs and guarantees that no
  // asynchronous VHF operation remains. Slot storage is static in the WDF
  // device context, so no callback-owned memory needs freeing here.
}

template<class request_t>
[[nodiscard]] NTSTATUS retrieve_request(
  WDFREQUEST request,
  request_t **const output) noexcept {
  PVOID raw = nullptr;
  size_t bytes = 0;
  NTSTATUS status = WdfRequestRetrieveInputBuffer(request, sizeof(lvg::request_header), &raw, &bytes);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  auto *const typed = static_cast<request_t *>(raw);
  if (!lvg::valid_request(typed, bytes)) {
    return STATUS_INVALID_BUFFER_SIZE;
  }
  *output = typed;
  return STATUS_SUCCESS;
}

void evt_io_device_control(
  WDFQUEUE queue,
  WDFREQUEST request,
  const size_t output_buffer_length,
  const size_t input_buffer_length,
  const ULONG io_control_code) {
  auto *const context = get_device_context(WdfIoQueueGetDevice(queue));
  const WDFFILEOBJECT owner = WdfRequestGetFileObject(request);
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
  ULONG_PTR information = 0;

  if (owner == nullptr) {
    WdfRequestComplete(request, STATUS_INVALID_HANDLE);
    return;
  }

#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  if (dispatch_keyboard_mouse(context, owner, request, output_buffer_length,
                              input_buffer_length, io_control_code, &status, &information)) {
    WdfRequestCompleteWithInformation(request, status, information);
    return;
  }
#else
  static_cast<void>(input_buffer_length);
#endif

  switch (io_control_code) {
    case lvg::ioctl_query_info: {
      // Two request shapes share this code (protocol.h, query_info_response):
      // the 8-byte device query every host sends, and a controller_id_request
      // asking for one slot's feedback_counters as well. METHOD_BUFFERED
      // shares one buffer for input and output, so the request is copied out
      // before the response overwrites it.
      PVOID raw = nullptr;
      size_t bytes = 0;
      status = WdfRequestRetrieveInputBuffer(request, sizeof(lvg::request_header), &raw, &bytes);
      if (!NT_SUCCESS(status)) {
        break;
      }
      lvg::controller_id_request controller_query {};
      bool per_controller = false;
      if (lvg::valid_request(static_cast<const lvg::query_info_request *>(raw), bytes)) {
        per_controller = false;
      } else if (lvg::valid_request(static_cast<const lvg::controller_id_request *>(raw), bytes)) {
        std::memcpy(&controller_query, raw, sizeof(controller_query));
        per_controller = true;
      } else {
        status = STATUS_INVALID_BUFFER_SIZE;
        break;
      }
      if (output_buffer_length < sizeof(lvg::query_info_response)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      lvg::query_info_response *output = nullptr;
      status = WdfRequestRetrieveOutputBuffer(
        request,
        sizeof(*output),
        reinterpret_cast<PVOID *>(&output),
        nullptr);
      if (!NT_SUCCESS(status)) {
        break;
      }
      if (per_controller) {
        status = query_controller_info(context, owner, controller_query, output);
      } else {
        fill_query_info(output);
      }
      if (NT_SUCCESS(status)) {
        information = sizeof(*output);
      }
      break;
    }
    case lvg::ioctl_create_controller: {
      lvg::create_controller_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status)) {
        status = create_controller(context, owner, *input);
      }
      break;
    }
    case lvg::ioctl_submit_touch_state: {
      lvg::touch_state_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status) && input->reserved != 0) {
        status = STATUS_INVALID_PARAMETER;
      }
      if (NT_SUCCESS(status)) {
        status = submit_touch_state(context, owner, *input);
      }
      break;
    }
    case lvg::ioctl_submit_motion_state: {
      lvg::motion_state_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status)) {
        const bool reserved_is_zero = input->reserved0[0] == 0 &&
                                      input->reserved0[1] == 0 &&
                                      input->reserved0[2] == 0;
        status = reserved_is_zero ? submit_motion_state(context, owner, *input)
                                  : STATUS_INVALID_PARAMETER;
      }
      break;
    }
    case lvg::ioctl_submit_battery_state: {
      lvg::battery_state_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status) && input->reserved != 0) {
        status = STATUS_INVALID_PARAMETER;
      }
      if (NT_SUCCESS(status)) {
        status = submit_battery_state(context, owner, *input);
      }
      break;
    }
    case lvg::ioctl_destroy_controller: {
      lvg::controller_id_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status)) {
        status = destroy_controller(context, owner, *input);
      }
      break;
    }
    case lvg::ioctl_set_steam_controller_attributes: {
      lvg::steam_controller_attributes_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status)) {
        status = set_steam_controller_attributes(context, owner, *input);
      }
      break;
    }
    case lvg::ioctl_submit_input_state: {
      lvg::input_state_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (NT_SUCCESS(status)) {
        status = submit_input_state(context, owner, *input);
      }
      break;
    }
    case lvg::ioctl_poll_feedback: {
      lvg::controller_id_request *input = nullptr;
      status = retrieve_request(request, &input);
      if (!NT_SUCCESS(status)) {
        break;
      }
      if (output_buffer_length < sizeof(lvg::feedback_event)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      lvg::feedback_event *output = nullptr;
      status = WdfRequestRetrieveOutputBuffer(
        request,
        sizeof(*output),
        reinterpret_cast<PVOID *>(&output),
        nullptr);
      if (NT_SUCCESS(status)) {
        // METHOD_BUFFERED: input and output share the system buffer, so the
        // request must be copied before the event is written over it.
        const lvg::controller_id_request request_copy = *input;
        status = poll_feedback(context, owner, request_copy, output);
        if (NT_SUCCESS(status)) {
          information = sizeof(*output);
        }
      }
      break;
    }
    default:
      break;
  }

  WdfRequestCompleteWithInformation(request, status, information);
}

void evt_file_create(WDFDEVICE, WDFREQUEST request, WDFFILEOBJECT file_object) {
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  // The source's own local target may use a null/unknown file per the INF.
  // Keep its create path working; private KM IOCTLs still require a real owner.
  if (file_object != nullptr) {
    auto *const file = get_keyboard_mouse_file_context(file_object);
    file->cleanup_started = false;
    file->opener_process_id = WdfRequestGetRequestorProcessId(request);
    // Pin the opener through file close so its PID cannot be reused to
    // authorize a process holding a duplicated device handle. The restricted
    // UMDF host cannot acquire this reference itself: open the process with
    // limited-query access under the explicitly granted client impersonation
    // context. No WDF calls are made inside that callback.
    file->opener_process = nullptr;
    if (file->opener_process_id != 0) {
      WdfRequestImpersonate(request, SecurityImpersonation,
        evt_keyboard_mouse_pin_opener, file);
    }
  }
#else
  static_cast<void>(file_object);
#endif
  WdfRequestComplete(request, STATUS_SUCCESS);
}

void evt_file_close(WDFFILEOBJECT file_object) {
  if (file_object == nullptr) return; // Internal local-target file policy.
  const WDFDEVICE device = WdfFileObjectGetDevice(file_object);
  auto *const context = get_device_context(device);
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  evt_keyboard_mouse_file_cleanup(file_object);
  auto *const file = get_keyboard_mouse_file_context(file_object);
  if (file->opener_process != nullptr) {
    CloseHandle(file->opener_process);
    file->opener_process = nullptr;
  }
  file->opener_process_id = 0;
#endif
  for (std::uint32_t controller_id = 0; controller_id < lvg::k_max_controllers; ++controller_id) {
    destroy_owned_controller(context, file_object, controller_id);
  }
}

// Tears down every HID child this device owns and drops the VHF file handle.
// Callers must hold neither lock. forget_target is set only when the target
// object itself is going away.
void stop_owned_controllers(device_context *const context, const bool forget_target) noexcept {
  VHFHANDLE handles[lvg::k_max_controllers] {};

  // Publish intent before waiting for a creator in VhfCreate/VhfStart. Its
  // adoption check and reentrant callbacks must not admit more work meanwhile.
  lock_context(context);
  context->stopping = true;
  context->powered = false;
  unlock_context(context);
  lock_lifetime(context);
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  lock_keyboard_mouse_rundown(context->keyboard_mouse);
#endif
  lock_context(context);
  const WDFTIMER timer = context->pid_timer;
  context->sc26_timer_running = false;
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  stop_keyboard_mouse_admission_locked(context->keyboard_mouse);
#endif
  for (auto &slot : context->controllers) {
    slot.feedback_pending = false;
    slot.haptic_count = 0;
    slot.settings_count = 0;
    if (slot.state == slot_state::active || slot.state == slot_state::starting) {
      slot.state = slot_state::stopping;
    } else if (slot.state == slot_state::lost) {
      reset_slot(&slot);
    }
  }
  unlock_context(context);
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  unlock_keyboard_mouse_rundown(context->keyboard_mouse);
  // Keep the shared target/file and controller storage until KM has drained
  // reserved submissions and synchronously removed its child.
  delete_stopped_keyboard_mouse(context);
#endif
  lock_context(context);
  context->vhf_file_handle = nullptr;
  if (forget_target) {
    context->local_vhf_target = nullptr;
    context->vhf_target_open = false;
  }
  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    auto &slot = context->controllers[index];
    if (slot.state == slot_state::stopping) {
      handles[index] = slot.vhf;
      slot.vhf = nullptr;
    }
  }
  unlock_context(context);

  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    if (handles[index] != nullptr) {
      wait_for_submits(context, context->controllers[index]);
      VhfDelete(handles[index], TRUE);
      // The slot has drained: release it so a restarted device can reuse it.
      lock_context(context);
      reset_slot(&context->controllers[index]);
      unlock_context(context);
    }
  }
  // Stopped outside state_lock because the tick callbacks acquire it.
  if (timer != nullptr) WdfTimerStop(timer, TRUE);
  stop_sc26_keepalive(context);
  unlock_lifetime(context);
}

// WDF guarantees that an I/O target's FileHandle remains valid through this
// target cleanup callback when the target is deleted while still open. The
// target is parented below state_lock and lifetime_gate, so both locks and the
// device context remain valid for the complete callback.
//
// Do not close the target here. It is being deleted while still open, which
// keeps its UMDF file handle valid through this callback; WDF closes it after
// VhfDelete has synchronously removed every virtual HID child.
void evt_vhf_target_cleanup(WDFOBJECT object) {
  auto *const target = get_target_context(reinterpret_cast<WDFIOTARGET>(object));
  auto *const context = target->device;
  if (context == nullptr) {
    return;
  }
  stop_owned_controllers(context, true);
}

// D0 exit serializes with creation and retires handles before forgetting their
// report buffers. Synchronous VhfDelete drains callbacks; its duration is owned
// by VHF and is not claimed to have a driver-enforced timeout.
void power_down_controllers(device_context *const context) noexcept {
  VHFHANDLE handles[lvg::k_max_controllers] {};

  lock_context(context);
  context->powered = false;
  unlock_context(context);
  lock_lifetime(context);
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  lock_keyboard_mouse_rundown(context->keyboard_mouse);
#endif
  lock_context(context);
  const WDFTIMER timer = context->pid_timer;
  context->sc26_timer_running = false;
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  stop_keyboard_mouse_admission_locked(context->keyboard_mouse);
#endif
  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    auto &slot = context->controllers[index];
    // The lifetime gate keeps creation from being part way through VhfStart, so
    // no slot is starting here.
    if (slot.state == slot_state::active && slot.vhf != nullptr) {
      slot.state = slot_state::stopping;
      slot.feedback_pending = false;
      handles[index] = slot.vhf;
    }
  }
  unlock_context(context);
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  unlock_keyboard_mouse_rundown(context->keyboard_mouse);
  delete_stopped_keyboard_mouse(context, true);
#endif
  lock_context(context);
  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    if (handles[index] != nullptr) context->controllers[index].vhf = nullptr;
  }
  unlock_context(context);

  // Stopped outside state_lock because the tick callbacks acquire it, and
  // before any deletion: the keep-alive tick copies slot.vhf and counts the
  // submission under state_lock but calls VhfReadReportSubmit outside it, so a
  // tick admitted before the handles were nulled may still be inside VHF.
  // Joining the worker ends that; wait_for_submits below covers the IOCTL and
  // readiness-callback submitters, as stop_owned_controllers does. The worker
  // restarts with the first input state after the slots are re-created.
  if (timer != nullptr) {
    WdfTimerStop(timer, TRUE);
  }
  stop_sc26_keepalive(context);

  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    if (handles[index] != nullptr) {
      // Nothing new can start: the handle is gone from the slot and the slot
      // is Stopping. Let a submission that already copied it return first.
      wait_for_submits(context, context->controllers[index]);
      VhfDelete(handles[index], TRUE);
    }
  }

  lock_context(context);
  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    auto &slot = context->controllers[index];
    if (handles[index] != nullptr && slot.state == slot_state::stopping) {
      const WDFFILEOBJECT owner = slot.owner;
      const lvg::profile profile = slot.selected_profile;
      reset_slot(&slot);
      slot.owner = owner;
      slot.selected_profile = profile;
      slot.state = slot_state::lost;
    }
  }
  unlock_context(context);
  unlock_lifetime(context);
}

NTSTATUS evt_d0_entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE) {
  auto *const context = get_device_context(device);
  lock_lifetime(context);
  lock_context(context);
  context->powered = true;
  unlock_context(context);
  unlock_lifetime(context);
  return STATUS_SUCCESS;
}

// Every way out of D0 comes through here: sleep, hibernate, shutdown, disable,
// and removal. Failing would only leave the device in a worse state.
NTSTATUS evt_d0_exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE) {
  power_down_controllers(get_device_context(device));
  return STATUS_SUCCESS;
}

// A UMDF source driver cannot open its own local target before the device is
// started: EvtDeviceAdd runs ahead of PnP start, the create fails with
// STATUS_DEVICE_NOT_READY, and the whole device stops with CM_PROB_FAILED_ADD.
// The documented VHF flow opens the target from the start path instead.
NTSTATUS evt_prepare_hardware(WDFDEVICE device, WDFCMRESLIST, WDFCMRESLIST) {
  auto *const context = get_device_context(device);

  lock_lifetime(context);
  lock_context(context);
  context->stopping = false;
  unlock_context(context);
  // A source device that cannot reach VHF yet still answers protocol queries
  // and retries the open when a controller is created, so a failure here must
  // not keep the device from starting.
  static_cast<void>(ensure_vhf_target_open(context));
  unlock_lifetime(context);
  return STATUS_SUCCESS;
}

NTSTATUS evt_release_hardware(WDFDEVICE device, WDFCMRESLIST) {
  auto *const context = get_device_context(device);
  stop_owned_controllers(context, false);

  lock_lifetime(context);
  lock_context(context);
  const WDFIOTARGET target = context->vhf_target_open ? context->local_vhf_target : nullptr;
  context->vhf_target_open = false;
  unlock_context(context);
  if (target != nullptr) {
    WdfIoTargetClose(target);
  }
  unlock_lifetime(context);
  return STATUS_SUCCESS;
}

void evt_device_cleanup(WDFOBJECT object) {
  auto *const context = get_device_context(reinterpret_cast<WDFDEVICE>(object));
  if (context == nullptr) {
    return;
  }
  // Release hardware already stopped the worker; this only drops the handles.
  stop_sc26_keepalive(context);
  if (context->sc26_keepalive_timer != nullptr) {
    CloseHandle(context->sc26_keepalive_timer);
    context->sc26_keepalive_timer = nullptr;
  }
  if (context->sc26_keepalive_stop != nullptr) {
    CloseHandle(context->sc26_keepalive_stop);
    context->sc26_keepalive_stop = nullptr;
  }
}

NTSTATUS evt_device_add(WDFDRIVER, PWDFDEVICE_INIT device_init) {
  // The INF installs this UMDF component above the inbox VHF function driver.
  // Tell WDF that this is a filter so VHF remains the sole power-policy owner
  // for the device stack.
  WdfFdoInitSetFilter(device_init);

  WDF_FILEOBJECT_CONFIG file_config;
  WDF_FILEOBJECT_CONFIG_INIT(
    &file_config,
    evt_file_create,
    evt_file_close,
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
    evt_keyboard_mouse_file_cleanup);
  // This filter completes private creates itself. Do not forward unmatched
  // cleanup/close requests to the underlying VHF function driver.
  file_config.AutoForwardCleanupClose = WdfFalse;
#else
    WDF_NO_EVENT_CALLBACK);
#endif

  WDF_OBJECT_ATTRIBUTES file_attributes;
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&file_attributes, keyboard_mouse_file_context);
#else
  WDF_OBJECT_ATTRIBUTES_INIT(&file_attributes);
#endif
  WdfDeviceInitSetFileObjectConfig(device_init, &file_config, &file_attributes);

  WDF_PNPPOWER_EVENT_CALLBACKS pnp_callbacks;
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp_callbacks);
  pnp_callbacks.EvtDevicePrepareHardware = evt_prepare_hardware;
  pnp_callbacks.EvtDeviceReleaseHardware = evt_release_hardware;
  pnp_callbacks.EvtDeviceD0Entry = evt_d0_entry;
  pnp_callbacks.EvtDeviceD0Exit = evt_d0_exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(device_init, &pnp_callbacks);

  WDF_OBJECT_ATTRIBUTES device_attributes;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&device_attributes, device_context);
  device_attributes.EvtCleanupCallback = evt_device_cleanup;

  WDFDEVICE device = nullptr;
  NTSTATUS status = WdfDeviceCreate(&device_init, &device_attributes, &device);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  auto *const context = get_device_context(device);
#if LVG_ENABLE_KEYBOARD_MOUSE_SOURCE
  // WDF supplies raw context memory; construct the FIFO before callbacks can
  // enter. It owns no resources requiring a later C++ destructor callback.
  static_assert(std::is_trivially_destructible_v<device_context>);
  ::new (static_cast<void *>(context)) device_context {};
  context->keyboard_mouse.parent = context;
  InitializeSRWLock(&context->keyboard_mouse.rundown_lock);
  InitializeConditionVariable(&context->keyboard_mouse.rundown_drained);
#else
  std::memset(context, 0, sizeof(*context));
#endif
  for (std::uint32_t index = 0; index < lvg::k_max_controllers; ++index) {
    context->controllers[index].parent = context;
    context->controllers[index].controller_id = index;
    context->controllers[index].state = slot_state::empty;
  }

  // The effect clock is an enhancement, not a prerequisite. Failing the whole
  // EvtDeviceAdd when it cannot be created takes the entire device down with
  // STATUS_NOT_SUPPORTED and leaves the control interface registered but
  // disabled, which reads as "driver installed but unusable". Without the timer
  // force feedback still tracks every report the host sends; only unattended
  // duration expiry and envelope shaping are lost.
  WDF_TIMER_CONFIG timer_config;
  WDF_TIMER_CONFIG_INIT_PERIODIC(&timer_config, evt_pid_tick, k_pid_tick_ms);
  timer_config.AutomaticSerialization = FALSE;
  WDF_OBJECT_ATTRIBUTES timer_attributes;
  WDF_OBJECT_ATTRIBUTES_INIT(&timer_attributes);
  timer_attributes.ParentObject = device;
  if (!NT_SUCCESS(WdfTimerCreate(&timer_config, &timer_attributes, &context->pid_timer))) {
    context->pid_timer = nullptr;
  }

  // Steam Controller keep-alive cadence; same optional footing as the effect clock.
  // A UMDF WDFTIMER fires on the system clock interrupt: 15.6 ms unless some
  // process has raised the timer resolution. The probe does (timeBeginPeriod(1)),
  // a streaming host does not, so over a stream the 4 ms tick ran at ~64 Hz and
  // the wire fell to ~115 reports/s with 16..19 ms gaps where the unit sends a
  // steady 250/s; WDF_TIMER_CONFIG::UseHighResolutionTimer is KMDF-only and
  // WdfTimerCreate refuses it here. A high-resolution waitable timer on a worker
  // thread holds the cadence whatever the resolution (Windows 10 1803 and later;
  // older hosts fall back to a plain waitable timer at the system resolution).
  context->sc26_keepalive_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  context->sc26_keepalive_timer =
    CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (context->sc26_keepalive_timer == nullptr) {
    context->sc26_keepalive_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
  }
  if (context->sc26_keepalive_stop == nullptr && context->sc26_keepalive_timer != nullptr) {
    CloseHandle(context->sc26_keepalive_timer);
    context->sc26_keepalive_timer = nullptr;
  }
  context->sc26_keepalive_thread = nullptr;
  context->sc26_timer_running = false;

  WDF_OBJECT_ATTRIBUTES lifetime_attributes;
  WDF_OBJECT_ATTRIBUTES_INIT(&lifetime_attributes);
  lifetime_attributes.ParentObject = device;
  status = WdfWaitLockCreate(&lifetime_attributes, &context->lifetime_gate);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  WDF_OBJECT_ATTRIBUTES state_attributes;
  WDF_OBJECT_ATTRIBUTES_INIT(&state_attributes);
  state_attributes.ParentObject = context->lifetime_gate;
  status = WdfWaitLockCreate(&state_attributes, &context->state_lock);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  WDF_OBJECT_ATTRIBUTES target_attributes;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&target_attributes, target_context);
  target_attributes.ParentObject = context->state_lock;
  target_attributes.EvtCleanupCallback = evt_vhf_target_cleanup;
  status = WdfIoTargetCreate(device, &target_attributes, &context->local_vhf_target);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  get_target_context(context->local_vhf_target)->device = context;

  status = WdfDeviceCreateDeviceInterface(device, &lvg::k_device_interface_guid, nullptr);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  WDF_IO_QUEUE_CONFIG queue_config;
  WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue_config, WdfIoQueueDispatchSequential);
  // Not power-managed: WDF requires that drivers above the power policy owner
  // (Vhf.sys) leave their queues unmanaged. Power is synchronized explicitly
  // instead. EvtDeviceD0Exit and every VHF call hold the lifetime gate, and a
  // create while the device is out of D0 fails at once with
  // STATUS_DEVICE_POWERED_OFF rather than waiting out the sleep in the queue.
  queue_config.PowerManaged = WdfFalse;
  queue_config.EvtIoDeviceControl = evt_io_device_control;
  return WdfIoQueueCreate(device, &queue_config, WDF_NO_OBJECT_ATTRIBUTES, nullptr);
}

}  // namespace

extern "C" NTSTATUS DriverEntry(
  PDRIVER_OBJECT driver_object,
  PUNICODE_STRING registry_path) {
  WDF_DRIVER_CONFIG config;
  WDF_DRIVER_CONFIG_INIT(&config, evt_device_add);
  config.DriverPoolTag = 'gVLV';

  return WdfDriverCreate(
    driver_object,
    registry_path,
    WDF_NO_OBJECT_ATTRIBUTES,
    &config,
    WDF_NO_HANDLE);
}
