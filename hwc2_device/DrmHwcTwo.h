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

#pragma once

#include <android-base/thread_annotations.h>
#include <hardware/hwcomposer2.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "compositor/DisplayInfo.h"
#include "drm/DrmHwc.h"

namespace android::drm_hwcomposer {

class DrmHwcTwo : public DrmHwc {
 public:
  DrmHwcTwo() = default;
  ~DrmHwcTwo() override;

  HWC2::Error RegisterCallback(int32_t descriptor, hwc2_callback_data_t data,
                               hwc2_function_pointer_t function);

  // DrmHwc
  void DeinitDisplays() override;
  [[nodiscard]] bool HasCallback() const override;
  void SendVsyncEventToClient(DisplayHandle display_handle, int64_t timestamp,
                              uint32_t vsync_period) const override;
  void SendVsyncPeriodTimingChangedEventToClient(
      DisplayHandle display_handle, int64_t timestamp) const override;
  void SendRefreshEventToClient(DisplayHandle display_handle) override;
  void SendHotplugEventToClient(DisplayHandle display_handle,
                                DisplayStatus display_status) override;
  void SendHdcpLevelsChangedEventToClient(
      DisplayHandle display_handle,
      std::optional<enum HdcpContentType> current_hdcp_level) override;

  bool GetMustValidateDisplay(DisplayHandle display_handle) const;
  void ClearMustValidateDisplay(DisplayHandle display_handle);

  std::string RefreshStateDump();
  std::string GetLastStateDump() const;

 private:
  mutable std::mutex callback_lock_;
  std::pair<HWC2_PFN_HOTPLUG, hwc2_callback_data_t> hotplug_callback_
      GUARDED_BY(callback_lock_){};
  std::pair<HWC2_PFN_VSYNC, hwc2_callback_data_t> vsync_callback_
      GUARDED_BY(callback_lock_){};
  std::pair<HWC2_PFN_VSYNC_2_4, hwc2_callback_data_t> vsync_2_4_callback_
      GUARDED_BY(callback_lock_){};
  std::pair<HWC2_PFN_VSYNC_PERIOD_TIMING_CHANGED, hwc2_callback_data_t>
      period_timing_changed_callback_ GUARDED_BY(callback_lock_){};
  std::pair<HWC2_PFN_REFRESH, hwc2_callback_data_t> refresh_callback_
      GUARDED_BY(callback_lock_){};
  std::pair<HWC2_PFN_SEAMLESS_POSSIBLE, hwc2_callback_data_t>
      seamless_possible_callback_ GUARDED_BY(callback_lock_){};

  mutable std::mutex display_state_lock_;
  std::set<DisplayHandle> must_validate_ GUARDED_BY(display_state_lock_);
  std::set<DisplayHandle> connected_displays_ GUARDED_BY(display_state_lock_);

  mutable std::mutex dump_lock_;
  std::string last_state_dump_ GUARDED_BY(dump_lock_);
};

}  // namespace android::drm_hwcomposer
