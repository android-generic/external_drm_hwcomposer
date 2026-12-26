/*
 * Copyright (C) 2016 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef LOG_TAG
#define LOG_TAG "drmhwc"
#endif

#include "DrmHwcTwo.h"

#include <cinttypes>
#include <cstdint>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

#include "compositor/DisplayInfo.h"
#include "drm/DrmHwc.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

DrmHwcTwo::~DrmHwcTwo() {
  StopEarlyBootAnimation();
  if (GetResMan().IsInitialized()) {
    GetResMan().DeInit();
  }
  DrmHwcTwo::DeinitDisplays();
}

void DrmHwcTwo::DeinitDisplays() {
  DrmHwc::DeinitDisplays();
  const std::scoped_lock lock(display_state_lock_);
  must_validate_.clear();
  connected_displays_.clear();
}

bool DrmHwcTwo::HasCallback() const {
  const std::scoped_lock lock(callback_lock_);
  return hotplug_callback_.first != nullptr;
}

HWC2::Error DrmHwcTwo::RegisterCallback(int32_t descriptor,
                                        hwc2_callback_data_t data,
                                        hwc2_function_pointer_t function) {
  switch (static_cast<HWC2::Callback>(descriptor)) {
    case HWC2::Callback::Hotplug: {
      if (function == nullptr) {
        bool had_callback = false;
        {
          const std::scoped_lock lock(GetResMan().GetMainLock());
          {
            const std::scoped_lock cb_lock(callback_lock_);
            had_callback = hotplug_callback_.first != nullptr;
            hotplug_callback_ = {};
          }
          DetachClient(had_callback);
          const std::scoped_lock state_lock(display_state_lock_);
          must_validate_.clear();
          connected_displays_.clear();
        }
        break;
      }

      {
        const std::scoped_lock lock(GetResMan().GetMainLock());
        const bool reattached = AttachClient();
        {
          const std::scoped_lock state_lock(display_state_lock_);
          if (reattached) {
            must_validate_.clear();
          }
          connected_displays_.clear();
        }
        const std::scoped_lock cb_lock(callback_lock_);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        hotplug_callback_ = std::make_pair(
            reinterpret_cast<HWC2_PFN_HOTPLUG>(function), data);
      }

      // Initialize DRM resources and flush queued hotplug events outside
      // GetMainLock() to avoid deadlocking when the client calls back into
      // HWC2 synchronously from its hotplug handler.
      if (!GetResMan().IsInitialized()) {
        GetResMan().Init();
      }
      FlushHotplugEvents();
      break;
    }
    case HWC2::Callback::Refresh: {
      const std::scoped_lock lock(callback_lock_);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      refresh_callback_ = std::make_pair(
          reinterpret_cast<HWC2_PFN_REFRESH>(function), data);
      break;
    }
    case HWC2::Callback::Vsync: {
      const std::scoped_lock lock(callback_lock_);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      vsync_callback_ = std::make_pair(
          reinterpret_cast<HWC2_PFN_VSYNC>(function), data);
      break;
    }
    case HWC2::Callback::Vsync_2_4: {
      const std::scoped_lock lock(callback_lock_);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      vsync_2_4_callback_ = std::make_pair(
          reinterpret_cast<HWC2_PFN_VSYNC_2_4>(function), data);
      break;
    }
    case HWC2::Callback::VsyncPeriodTimingChanged: {
      const std::scoped_lock lock(callback_lock_);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      period_timing_changed_callback_ = std::make_pair(
          reinterpret_cast<HWC2_PFN_VSYNC_PERIOD_TIMING_CHANGED>(function),
          data);
      break;
    }
    case HWC2::Callback::SeamlessPossible: {
      const std::scoped_lock lock(callback_lock_);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      seamless_possible_callback_ = std::make_pair(
          reinterpret_cast<HWC2_PFN_SEAMLESS_POSSIBLE>(function), data);
      break;
    }
    default:
      return HWC2::Error::BadParameter;
  }
  return HWC2::Error::None;
}

void DrmHwcTwo::SendHotplugEventToClient(DisplayHandle display_handle,
                                         DisplayStatus display_status) {
  int32_t connection = HWC2_CONNECTION_DISCONNECTED;
  switch (display_status) {
    case DrmHwc::kDisconnected:
      connection = HWC2_CONNECTION_DISCONNECTED;
      break;
    case DrmHwc::kConnected:
    case DrmHwc::kLinkTrainingFailed:
      // HWC2 has no dedicated link-error hotplug event. Re-sending CONNECTED
      // after OnLinkTrainingFailed() prompts SurfaceFlinger to re-query the
      // pruned display configs.
      connection = HWC2_CONNECTION_CONNECTED;
      break;
    case DrmHwc::kIncompatibleCable:
      ALOGW("Display %" PRId64
            " reported incompatible cable; HWC2 has no cable error event",
            display_handle);
      return;
  }

  if (connection == HWC2_CONNECTION_DISCONNECTED) {
    ClearMustValidateDisplay(display_handle);
    const std::scoped_lock lock(display_state_lock_);
    // Clearing before sending the event drops subsequent refresh events
    // immediately.
    connected_displays_.erase(display_handle);
  }

  std::pair<HWC2_PFN_HOTPLUG, hwc2_callback_data_t> hc;
  {
    const std::scoped_lock lock(callback_lock_);
    hc = hotplug_callback_;
  }
  if (hc.first == nullptr) {
    return;
  }

  hc.first(hc.second, static_cast<hwc2_display_t>(display_handle), connection);

  if (connection == HWC2_CONNECTION_CONNECTED) {
    const std::scoped_lock lock(display_state_lock_);
    // Populating connected_displays_ after the callback returns ensures the
    // client has handled hotplug connect before any refresh callbacks arrive.
    connected_displays_.insert(display_handle);
  }
}

void DrmHwcTwo::SendVsyncEventToClient(DisplayHandle display_handle,
                                       int64_t timestamp,
                                       uint32_t vsync_period) const {
  std::pair<HWC2_PFN_VSYNC_2_4, hwc2_callback_data_t> vsync_2_4;
  std::pair<HWC2_PFN_VSYNC, hwc2_callback_data_t> vsync;
  {
    const std::scoped_lock lock(callback_lock_);
    vsync_2_4 = vsync_2_4_callback_;
    vsync = vsync_callback_;
  }

  if (vsync_2_4.first != nullptr) {
    vsync_2_4.first(vsync_2_4.second,
                    static_cast<hwc2_display_t>(display_handle), timestamp,
                    vsync_period);
  } else if (vsync.first != nullptr) {
    vsync.first(vsync.second, static_cast<hwc2_display_t>(display_handle),
                timestamp);
  }
}

void DrmHwcTwo::SendVsyncPeriodTimingChangedEventToClient(
    DisplayHandle display_handle, int64_t timestamp) const {
  std::pair<HWC2_PFN_VSYNC_PERIOD_TIMING_CHANGED, hwc2_callback_data_t> cb;
  {
    const std::scoped_lock lock(callback_lock_);
    cb = period_timing_changed_callback_;
  }
  if (cb.first == nullptr) {
    return;
  }

  hwc_vsync_period_change_timeline_t timeline = {
      .newVsyncAppliedTimeNanos = timestamp,
      .refreshRequired = false,
      .refreshTimeNanos = 0,
  };
  cb.first(cb.second, static_cast<hwc2_display_t>(display_handle), &timeline);
}

void DrmHwcTwo::SendRefreshEventToClient(DisplayHandle display_handle) {
  {
    const std::scoped_lock lock(display_state_lock_);
    must_validate_.insert(display_handle);
  }

  std::pair<HWC2_PFN_REFRESH, hwc2_callback_data_t> cb;
  {
    const std::scoped_lock lock(callback_lock_);
    cb = refresh_callback_;
  }
  if (cb.first == nullptr) {
    return;
  }

  {
    const std::scoped_lock lock(display_state_lock_);
    if (connected_displays_.count(display_handle) == 0) {
      return;
    }
  }

  cb.first(cb.second, static_cast<hwc2_display_t>(display_handle));
}

void DrmHwcTwo::SendHdcpLevelsChangedEventToClient(
    DisplayHandle /*display_handle*/,
    std::optional<enum HdcpContentType> /*current_hdcp_level*/) {
  // HWC2 / composer@2.4 has no HDCP level callback.
}

bool DrmHwcTwo::GetMustValidateDisplay(DisplayHandle display_handle) const {
  const std::scoped_lock lock(display_state_lock_);
  return must_validate_.find(display_handle) != must_validate_.end();
}

void DrmHwcTwo::ClearMustValidateDisplay(DisplayHandle display_handle) {
  const std::scoped_lock lock(display_state_lock_);
  must_validate_.erase(display_handle);
}

std::string DrmHwcTwo::RefreshStateDump() {
  std::stringstream output;
  output << DumpState();
  output << "\n- Backends\n";
  auto dump = GetResMan().DumpBackends();
  output << dump.value_or("N/A\n");

  auto dump_str = output.str();
  const std::scoped_lock lock(dump_lock_);
  last_state_dump_ = dump_str;
  return dump_str;
}

std::string DrmHwcTwo::GetLastStateDump() const {
  const std::scoped_lock lock(dump_lock_);
  return last_state_dump_;
}

}  // namespace android::drm_hwcomposer
