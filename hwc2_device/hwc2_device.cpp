/*
 * Copyright (C) 2022 The Android Open Source Project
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

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
// #define LOG_NDEBUG 0 // Uncomment to see HWC2 API calls in logcat

#ifndef LOG_TAG
#define LOG_TAG "drmhwc"
#endif

#define ATRACE_TAG (ATRACE_TAG_GRAPHICS | ATRACE_TAG_HAL)

#include <cutils/native_handle.h>
#include <hardware/hwcomposer2.h>
#include <system/graphics.h>
#include <ui/GraphicTypes.h>
#include <utils/Trace.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/Backend.h"
#include "bufferinfo/BufferInfo.h"
#include "bufferinfo/BufferInfoGetter.h"
#include "compositor/DisplayInfo.h"
#include "compositor/LayerData.h"
#include "drm/DrmDevice.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmHwc.h"
#include "drm/ResourceManager.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcDisplayConfigs.h"
#include "hwc/HwcLayer.h"
#include "hwc2_device/DrmHwcTwo.h"
#include "utils/fd.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

namespace {

constexpr size_t kMaxCachedBuffers = 64;

int32_t ToHwc2Error(HWC2::Error err) {
  return static_cast<int32_t>(err);
}

int32_t ConfigErrorToHwc2(HwcDisplay::ConfigError result) {
  switch (result) {
    case HwcDisplay::ConfigError::kBadDisplay:
      return ToHwc2Error(HWC2::Error::BadDisplay);
    case HwcDisplay::ConfigError::kBadConfig:
      return ToHwc2Error(HWC2::Error::BadConfig);
    case HwcDisplay::ConfigError::kSeamlessNotAllowed:
      return ToHwc2Error(HWC2::Error::SeamlessNotAllowed);
    case HwcDisplay::ConfigError::kSeamlessNotPossible:
      return ToHwc2Error(HWC2::Error::SeamlessNotPossible);
    case HwcDisplay::ConfigError::kConfigFailed:
      return ToHwc2Error(HWC2::Error::BadConfig);
    case HwcDisplay::ConfigError::kNone:
      return ToHwc2Error(HWC2::Error::None);
  }
}

int32_t DisplayErrorToHwc2(HwcDisplay::Error err) {
  switch (err) {
    case HwcDisplay::Error::kNone:
      return ToHwc2Error(HWC2::Error::None);
    case HwcDisplay::Error::kBadParameter:
      return ToHwc2Error(HWC2::Error::BadParameter);
    case HwcDisplay::Error::kUnsupported:
      return ToHwc2Error(HWC2::Error::Unsupported);
  }
}

auto ImportFb(const HwcDisplay &display, BufferInfo &bi)
    -> std::shared_ptr<IDrmFbIdHandle> {
  if (display.IsInHeadlessMode()) {
    return nullptr;
  }
  return std::static_pointer_cast<IDrmFbIdHandle>(
      display.GetPipe().importer->GetOrCreateFbId(&bi));
}

// Bounded LRU cache of BufferInfo and imported DRM framebuffer handles for an
// HWC2 layer, client target, or virtual display output buffer.
//
// In HWC2 (composer@2.1-2.4), ComposerResources already imports and owns the
// gralloc buffer handles per slot, so HWC2 does not need to re-import handles
// via GraphicBufferMapper. Entries are bound to the display's active
// DrmFbImporter (so headless mode is never cached and pipeline swaps re-probe).
// Failed FB imports (e.g. non-scannable virgl buffers) are also negative-cached
// with cleared prime_fds so non-scannable buffers fall back to client
// composition without repeating failing AddFB2 ioctls on every frame.
class Hwc2BufferCache : public FrontendLayerBase {
 public:
  auto HandleNextBuffer(const HwcDisplay &display, buffer_handle_t handle,
                        SharedFd fence) -> std::optional<HwcLayer::Buffer> {
    if (handle == nullptr) {
      return std::nullopt;
    }

    auto *bi_getter = BufferInfoGetter::GetInstance();
    if (bi_getter == nullptr) {
      ALOGE("BufferInfoGetter is not initialized");
      return std::nullopt;
    }

    const DrmFbImporter *current_importer = display.IsInHeadlessMode()
                                                ? nullptr
                                                : display.GetPipe().importer;

    auto unique_id = bi_getter->GetUniqueId(handle);
    if (unique_id.has_value()) {
      auto it = index_.find(*unique_id);
      if (it != index_.end()) {
        if (current_importer != nullptr &&
            it->second->second.importer == current_importer) {
          lru_.splice(lru_.begin(), lru_, it->second);
          return HwcLayer::Buffer{
              .bi = it->second->second.bi,
              .fb = it->second->second.fb,
              .fence = std::move(fence),
          };
        }
        lru_.erase(it->second);
        index_.erase(it);
      }
    }

    auto bi = bi_getter->GetBoInfo(handle);
    if (!bi.has_value()) {
      ALOGE("Failed to get BufferInfo for handle %p", handle);
      return std::nullopt;
    }

    auto fb = ImportFb(display, *bi);
    if (unique_id.has_value() && current_importer != nullptr) {
      if (lru_.size() >= kMaxCachedBuffers) {
        index_.erase(lru_.back().first);
        lru_.pop_back();
      }
      BufferInfo cached_bi = *bi;
      if (fb == nullptr) {
        for (int &fd : cached_bi.prime_fds) {
          fd = -1;
        }
      }
      lru_.emplace_front(*unique_id, CacheEntry{.bi = std::move(cached_bi),
                                                .fb = fb,
                                                .importer = current_importer});
      index_[*unique_id] = lru_.begin();
    }

    return HwcLayer::Buffer{
        .bi = std::move(*bi),
        .fb = std::move(fb),
        .fence = std::move(fence),
    };
  }

  void Clear() {
    index_.clear();
    lru_.clear();
  }

 private:
  struct CacheEntry {
    BufferInfo bi;
    std::shared_ptr<IDrmFbIdHandle> fb;
    const DrmFbImporter *importer = nullptr;
  };

  using LruList = std::list<std::pair<BufferUniqueId, CacheEntry>>;
  LruList lru_;
  std::unordered_map<BufferUniqueId, LruList::iterator> index_;
};

auto GetHwc2BufferCache(HwcLayer &layer) -> std::shared_ptr<Hwc2BufferCache> {
  auto frontend_private_data = layer.GetFrontendPrivateData();
  if (!frontend_private_data) {
    frontend_private_data = std::make_shared<Hwc2BufferCache>();
    layer.SetFrontendPrivateData(frontend_private_data);
  }
  return std::static_pointer_cast<Hwc2BufferCache>(frontend_private_data);
}

class Hwc2DeviceDisplay : public FrontendDisplayBase {
 public:
  std::vector<HwcDisplay::ReleaseFence> release_fences;
  std::vector<HwcDisplay::ChangedLayer> changed_layers;
  std::vector<ILayerId> punch_out_layers;
  bool validated = false;

  int64_t next_layer_id = 1;

  std::shared_ptr<Hwc2BufferCache> output_buffer_cache;
};

auto GetHwc2DeviceDisplay(HwcDisplay &display)
    -> std::shared_ptr<Hwc2DeviceDisplay> {
  auto frontend_private_data = display.GetFrontendPrivateData();
  if (!frontend_private_data) {
    frontend_private_data = std::make_shared<Hwc2DeviceDisplay>();
    display.SetFrontendPrivateData(frontend_private_data);
  }
  return std::static_pointer_cast<Hwc2DeviceDisplay>(frontend_private_data);
}

// Normalize legacy v0 dataspace enum values into their standard/transfer/range
// bitfield equivalents so mask-based decoding handles both legacy and v0 forms.
int32_t NormalizeDataspace(int32_t dataspace) {
  switch (dataspace) {
    case HAL_DATASPACE_SRGB_LINEAR:
      return HAL_DATASPACE_V0_SRGB_LINEAR;
    case HAL_DATASPACE_SRGB:
      return HAL_DATASPACE_V0_SRGB;
    case HAL_DATASPACE_JFIF:
      return HAL_DATASPACE_V0_JFIF;
    case HAL_DATASPACE_BT601_625:
      return HAL_DATASPACE_V0_BT601_625;
    case HAL_DATASPACE_BT601_525:
      return HAL_DATASPACE_V0_BT601_525;
    case HAL_DATASPACE_BT709:
      return HAL_DATASPACE_V0_BT709;
    default:
      return dataspace;
  }
}

std::optional<HwcColorspace> Hwc2ToColorspace(int32_t dataspace) {
  const int32_t normalized = NormalizeDataspace(dataspace);
  switch (normalized & HAL_DATASPACE_STANDARD_MASK) {
    case HAL_DATASPACE_STANDARD_BT709:
      return HwcColorspace::kBt709;
    case HAL_DATASPACE_STANDARD_BT601_625:
    case HAL_DATASPACE_STANDARD_BT601_625_UNADJUSTED:
    case HAL_DATASPACE_STANDARD_BT601_525:
    case HAL_DATASPACE_STANDARD_BT601_525_UNADJUSTED:
      return HwcColorspace::kBt601;
    case HAL_DATASPACE_STANDARD_DCI_P3:
      return HwcColorspace::kDciP3;
    case HAL_DATASPACE_STANDARD_BT2020:
    case HAL_DATASPACE_STANDARD_BT2020_CONSTANT_LUMINANCE:
      return HwcColorspace::kBt2020;
    case HAL_DATASPACE_UNKNOWN:
      return HwcColorspace::kDefault;
    default:
      ALOGE("Unsupported dataspace standard: 0x%x",
            normalized & HAL_DATASPACE_STANDARD_MASK);
      return std::nullopt;
  }
}

std::optional<BufferColorEncoding> Hwc2ToColorEncoding(int32_t dataspace) {
  const int32_t normalized = NormalizeDataspace(dataspace);
  switch (normalized & HAL_DATASPACE_STANDARD_MASK) {
    case HAL_DATASPACE_STANDARD_BT709:
      return BufferColorEncoding::kItuRec709;
    case HAL_DATASPACE_STANDARD_BT601_625:
    case HAL_DATASPACE_STANDARD_BT601_625_UNADJUSTED:
    case HAL_DATASPACE_STANDARD_BT601_525:
    case HAL_DATASPACE_STANDARD_BT601_525_UNADJUSTED:
      return BufferColorEncoding::kItuRec601;
    case HAL_DATASPACE_STANDARD_BT2020:
    case HAL_DATASPACE_STANDARD_BT2020_CONSTANT_LUMINANCE:
      return BufferColorEncoding::kItuRec2020;
    case HAL_DATASPACE_STANDARD_DCI_P3:
    case HAL_DATASPACE_UNKNOWN:
      return BufferColorEncoding::kUndefined;
    default:
      ALOGE("Unsupported color encoding standard: 0x%x",
            normalized & HAL_DATASPACE_STANDARD_MASK);
      return std::nullopt;
  }
}

std::optional<BufferSampleRange> Hwc2ToSampleRange(int32_t dataspace) {
  const int32_t normalized = NormalizeDataspace(dataspace);
  switch (normalized & HAL_DATASPACE_RANGE_MASK) {
    case HAL_DATASPACE_RANGE_EXTENDED:
      [[fallthrough]];
    case HAL_DATASPACE_RANGE_FULL:
      return BufferSampleRange::kFullRange;
    case HAL_DATASPACE_RANGE_LIMITED:
      return BufferSampleRange::kLimitedRange;
    case HAL_DATASPACE_UNKNOWN:
      return BufferSampleRange::kUndefined;
    default:
      ALOGE("Unsupported dataspace range: 0x%x",
            normalized & HAL_DATASPACE_RANGE_MASK);
      return std::nullopt;
  }
}

std::optional<TransferFunction> Hwc2ToTransferFunc(int32_t dataspace) {
  const int32_t normalized = NormalizeDataspace(dataspace);
  switch (normalized & HAL_DATASPACE_TRANSFER_MASK) {
    case HAL_DATASPACE_TRANSFER_ST2084:
      return TransferFunction::kPq;
    case HAL_DATASPACE_TRANSFER_HLG:
      return TransferFunction::kHlg;
    case HAL_DATASPACE_TRANSFER_SRGB:
      return TransferFunction::kSrgb;
    case HAL_DATASPACE_TRANSFER_SMPTE_170M:
      return TransferFunction::kSmpte170M;
    case HAL_DATASPACE_TRANSFER_UNSPECIFIED:
      return TransferFunction::kUnknown;
    default:
      ALOGE("Unsupported dataspace transfer function: 0x%x",
            normalized & HAL_DATASPACE_TRANSFER_MASK);
      return std::nullopt;
  }
}

int32_t ToHwc2PixelFormat(BufferFormat format) {
  switch (format) {
    case BufferFormat::kRgba8888:
      return HAL_PIXEL_FORMAT_RGBA_8888;
    case BufferFormat::kXrgb8888:
      return HAL_PIXEL_FORMAT_RGBX_8888;
    case BufferFormat::kRgbaFp16:
      return HAL_PIXEL_FORMAT_RGBA_FP16;
    case BufferFormat::kRgba1010102:
      return HAL_PIXEL_FORMAT_RGBA_1010102;
    case BufferFormat::kR8:
    case BufferFormat::kUndefined:
    default:
      ALOGW("Unsupported buffer format: %u, using RGBA_8888 instead.",
            static_cast<uint32_t>(format));
      return HAL_PIXEL_FORMAT_RGBA_8888;
  }
}

int32_t ToHwc2Dataspace(HwcColorspace colorspace) {
  switch (colorspace) {
    case HwcColorspace::kBt601:
      return HAL_DATASPACE_V0_BT601_625;
    case HwcColorspace::kDciP3:
      return HAL_DATASPACE_DISPLAY_P3;
    case HwcColorspace::kBt2020:
      return HAL_DATASPACE_BT2020;
    case HwcColorspace::kBt709:
    case HwcColorspace::kDefault:
      return HAL_DATASPACE_V0_SRGB;
  }
  ALOGW("Unsupported colorspace: %d, using SRGB instead.",
        static_cast<int32_t>(colorspace));
  return HAL_DATASPACE_V0_SRGB;
}

// Same mapping as SurfaceFlinger's colorModeToDataspace(), so the requested
// client target dataspace matches the active color mode. NATIVE maps to
// UNKNOWN, which SurfaceFlinger ignores.
int32_t ToHwc2ClientTargetDataspace(ColorMode color_mode) {
  switch (color_mode) {
    case ColorMode::kSrgb:
      return HAL_DATASPACE_V0_SRGB;
    case ColorMode::kDisplayP3:
      return HAL_DATASPACE_DISPLAY_P3;
    case ColorMode::kDisplayBt2020:
      return HAL_DATASPACE_DISPLAY_BT2020;
    case ColorMode::kBt2100Hlg:
      return HAL_DATASPACE_BT2020_HLG;
    case ColorMode::kBt2100Pq:
      return HAL_DATASPACE_BT2020_PQ;
    default:
      return HAL_DATASPACE_UNKNOWN;
  }
}

int32_t ToHwc2Composition(CompositionType composition_type) {
  switch (composition_type) {
    case CompositionType::kInvalid:
      return static_cast<int32_t>(HWC2::Composition::Invalid);
    case CompositionType::kClient:
    // Occluded layers are exposed as client composited to SurfaceFlinger, but
    // dropped by drmhwc before committing.
    case CompositionType::kDeviceOccluded:
    case CompositionType::kDisplayDecoration:
      return static_cast<int32_t>(HWC2::Composition::Client);
    case CompositionType::kDevice:
      return static_cast<int32_t>(HWC2::Composition::Device);
    case CompositionType::kSolidColor:
      return static_cast<int32_t>(HWC2::Composition::SolidColor);
    case CompositionType::kCursor:
      return static_cast<int32_t>(HWC2::Composition::Cursor);
  }
  return static_cast<int32_t>(HWC2::Composition::Invalid);
}

struct Drmhwc2Device : hwc2_device {
  DrmHwcTwo drmhwctwo;
};

DrmHwcTwo *ToDrmHwcTwo(hwc2_device_t *dev) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  return &static_cast<Drmhwc2Device *>(dev)->drmhwctwo;
}

template <typename PFN, typename T>
hwc2_function_pointer_t ToHook(T function) {
  static_assert(std::is_same_v<PFN, T>, "Incompatible HWC2 fn pointer");
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<hwc2_function_pointer_t>(function);
}

int HookDevClose(hw_device_t *dev) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  auto *hwc2_dev = reinterpret_cast<hwc2_device_t *>(dev);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  const std::unique_ptr<Drmhwc2Device> ctx(
      static_cast<Drmhwc2Device *>(hwc2_dev));
  return 0;
}

void HookDevGetCapabilities(hwc2_device_t * /*dev*/, uint32_t *out_count,
                            int32_t *out_capabilities) {
  if (out_count == nullptr) {
    return;
  }

  std::vector<int32_t> caps;
  // Do not advertise HWC2_CAPABILITY_PRESENT_FENCE_IS_NOT_RELIABLE: Android's
  // composer@2.1-2.4 passthrough HwcHalImpl::initWithModule() hardcodes
  // requireReliablePresentFence = true and aborts HAL startup if a native HWC2
  // module reports it (it is only permitted for Hwc2On1Adapter).
  // if (Properties::IsPresentFenceNotReliable()) {
  //   caps.push_back(HWC2_CAPABILITY_PRESENT_FENCE_IS_NOT_RELIABLE);
  // }

  if (Properties::GetCtmHandling() == CtmHandling::kDrmOrIgnore) {
    caps.push_back(HWC2_CAPABILITY_SKIP_CLIENT_COLOR_TRANSFORM);
  }

  if (out_capabilities == nullptr) {
    *out_count = static_cast<uint32_t>(caps.size());
    return;
  }

  const uint32_t num_caps = std::min<uint32_t>(
      *out_count, static_cast<uint32_t>(caps.size()));
  for (uint32_t i = 0; i < num_caps; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_capabilities[i] = caps[i];
  }
  *out_count = num_caps;
}

/* Device functions */

void Dump(hwc2_device_t *device, uint32_t *out_size, char *out_buffer) {
  if (out_size == nullptr) {
    return;
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  if (out_buffer != nullptr) {
    const std::string last_dump = hwc->GetLastStateDump();
    const auto copied_bytes = last_dump.copy(out_buffer, *out_size);
    *out_size = static_cast<uint32_t>(copied_bytes);
    return;
  }

  const std::string new_dump = hwc->RefreshStateDump();
  *out_size = static_cast<uint32_t>(new_dump.size());
}

int32_t CreateVirtualDisplay(hwc2_device_t *device, uint32_t width,
                             uint32_t height, int32_t * /*format*/,
                             hwc2_display_t *out_display_handle) {
  ALOGV("CreateVirtualDisplay");
  if (out_display_handle == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  std::optional<DisplayHandle> display_handle;
  {
    const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
    display_handle = hwc->CreateVirtualDisplay(width, height);
  }
  if (!display_handle) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  *out_display_handle = static_cast<hwc2_display_t>(display_handle.value());
  return ToHwc2Error(HWC2::Error::None);
}

int32_t DestroyVirtualDisplay(hwc2_device_t *device, hwc2_display_t display) {
  ALOGV("DestroyVirtualDisplay");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());

  const auto display_handle = static_cast<DisplayHandle>(display);
  if (!hwc->GetConstDisplay(display_handle)) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  if (!hwc->DestroyVirtualDisplay(display_handle)) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }
  return ToHwc2Error(HWC2::Error::None);
}

uint32_t GetMaxVirtualDisplayCount(hwc2_device_t *device) {
  ALOGV("GetMaxVirtualDisplayCount");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  return hwc->GetMaxVirtualDisplayCount();
}

int32_t RegisterCallback(hwc2_device_t *device, int32_t descriptor,
                         hwc2_callback_data_t data,
                         hwc2_function_pointer_t function) {
  ALOGV("RegisterCallback");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  return ToHwc2Error(hwc->RegisterCallback(descriptor, data, function));
}

int32_t GetDataspaceSaturationMatrix(hwc2_device_t * /*device*/,
                                     int32_t dataspace, float *out_matrix) {
  ALOGV("GetDataspaceSaturationMatrix");
  if (out_matrix == nullptr ||
      (dataspace != HAL_DATASPACE_SRGB_LINEAR &&
       dataspace != HAL_DATASPACE_V0_SRGB_LINEAR)) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  std::copy(kIdentityMatrix.begin(), kIdentityMatrix.end(), out_matrix);
  return ToHwc2Error(HWC2::Error::None);
}

/* Display functions */

int32_t CreateLayer(hwc2_device_t *device, hwc2_display_t display,
                    hwc2_layer_t *out_layer) {
  ALOGV("CreateLayer");
  if (out_layer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto hwc2display = GetHwc2DeviceDisplay(idisplay);

  if (!idisplay.CreateLayer(hwc2display->next_layer_id)) {
    return ToHwc2Error(HWC2::Error::NoResources);
  }

  *out_layer = static_cast<hwc2_layer_t>(hwc2display->next_layer_id);
  hwc2display->next_layer_id++;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t DestroyLayer(hwc2_device_t *device, hwc2_display_t display,
                     hwc2_layer_t layer) {
  ALOGV("DestroyLayer");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  if (!display_result->Get().DestroyLayer(static_cast<ILayerId>(layer))) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetActiveConfig(hwc2_device_t *device, hwc2_display_t display,
                        hwc2_config_t *out_config) {
  ALOGV("GetActiveConfig");
  if (out_config == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  // If a config has been queued, it is considered the "active" config.
  const HwcDisplayConfig *hwc_config = display_result->Get()
                                           .GetLastRequestedConfig();
  if (hwc_config == nullptr) {
    return ToHwc2Error(HWC2::Error::BadConfig);
  }

  *out_config = static_cast<hwc2_config_t>(hwc_config->id);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayRequests(hwc2_device_t *device, hwc2_display_t display,
                           int32_t *out_display_requests,
                           uint32_t *out_num_elements, hwc2_layer_t *out_layers,
                           int32_t *out_layer_requests) {
  ALOGV("GetDisplayRequests");
  if (out_display_requests == nullptr || out_num_elements == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto hwc2display = GetHwc2DeviceDisplay(display_result->Get());
  if (!hwc2display->validated) {
    return ToHwc2Error(HWC2::Error::NotValidated);
  }

  *out_display_requests = 0;

  const auto &punch_out_layers = hwc2display->punch_out_layers;
  if (out_layers == nullptr || out_layer_requests == nullptr) {
    *out_num_elements = static_cast<uint32_t>(punch_out_layers.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_elements = std::min<uint32_t>(
      *out_num_elements, static_cast<uint32_t>(punch_out_layers.size()));
  for (uint32_t i = 0; i < num_elements; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_layers[i] = static_cast<hwc2_layer_t>(punch_out_layers[i]);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_layer_requests[i] = HWC2_LAYER_REQUEST_CLEAR_CLIENT_TARGET;
  }
  *out_num_elements = num_elements;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayType(hwc2_device_t *device, hwc2_display_t display,
                       int32_t *out_type) {
  ALOGV("GetDisplayType");
  if (out_type == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  switch (display_result->Get().GetDisplayType()) {
    case HwcDisplay::DisplayType::kVirtual:
      *out_type = static_cast<int32_t>(HWC2::DisplayType::Virtual);
      break;
    case HwcDisplay::DisplayType::kInternal:
    case HwcDisplay::DisplayType::kExternal:
      *out_type = static_cast<int32_t>(HWC2::DisplayType::Physical);
      break;
  }
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDozeSupport(hwc2_device_t *device, hwc2_display_t display,
                       int32_t *out_support) {
  ALOGV("GetDozeSupport");
  if (out_support == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &idisplay = display_result->Get();
  const bool supports_doze = !idisplay.IsInHeadlessMode() &&
                             idisplay.GetPipe().device->GetBackend()
                                 .SupportsDoze();
  *out_support = supports_doze ? 1 : 0;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetClientTargetSupport(hwc2_device_t *device, hwc2_display_t display,
                               uint32_t width, uint32_t height, int32_t format,
                               int32_t dataspace) {
  ALOGV("GetClientTargetSupport");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &idisplay = display_result->Get();
  const HwcDisplayConfig *config = idisplay.GetLastRequestedConfig();
  if (config != nullptr &&
      (width != config->mode.GetRawMode().hdisplay ||
       height != config->mode.GetRawMode().vdisplay)) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  switch (format) {
    case HAL_PIXEL_FORMAT_RGBA_8888:
    case HAL_PIXEL_FORMAT_RGBX_8888:
    case HAL_PIXEL_FORMAT_RGBA_1010102:
    case HAL_PIXEL_FORMAT_RGBA_FP16:
      break;
    default:
      return ToHwc2Error(HWC2::Error::Unsupported);
  }

  if (dataspace != HAL_DATASPACE_UNKNOWN &&
      (!Hwc2ToColorspace(dataspace).has_value() ||
       !Hwc2ToSampleRange(dataspace).has_value() ||
       !Hwc2ToTransferFunc(dataspace).has_value())) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetClientTarget(hwc2_device_t *device, hwc2_display_t display,
                        buffer_handle_t target, int32_t acquire_fence,
                        int32_t dataspace, hwc_region_t damage) {
  ALOGV("SetClientTarget");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto &client_layer = idisplay.GetClientLayer();
  auto cache = GetHwc2BufferCache(client_layer);

  if (target == nullptr) {
    // Returning HWC2_ERROR_NONE transfers fence ownership to HWC2.
    (void)MakeSharedFd(acquire_fence);
    cache->Clear();
    client_layer.InvalidateBuffer();
    return ToHwc2Error(HWC2::Error::None);
  }

  // Only wrap acquire_fence after buffer import succeeds; on error the caller
  // retains ownership and closes acquire_fence.
  auto buffer = cache->HandleNextBuffer(idisplay, target, SharedFd{});
  if (!buffer) {
    ALOGE("Failed to process client target");
    return ToHwc2Error(HWC2::Error::BadParameter);
  }
  buffer->fence = MakeSharedFd(acquire_fence);

  HwcLayer::LayerProperties properties = {
      .buffer = std::move(buffer),
      .color_encoding = Hwc2ToColorEncoding(dataspace),
      .sample_range = Hwc2ToSampleRange(dataspace),
      .colorspace = Hwc2ToColorspace(dataspace),
      .transfer_func = Hwc2ToTransferFunc(dataspace),
  };
  if (damage.numRects > 0 && damage.rects != nullptr) {
    properties.damage = DamageInfo{};
    for (size_t i = 0; i < damage.numRects; ++i) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      const auto rect = damage.rects[i];
      properties.damage->dmg_rects.emplace_back(
          IRect{.left = rect.left,
                .top = rect.top,
                .right = rect.right,
                .bottom = rect.bottom});
    }
  }

  client_layer.SetLayerProperties(properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetColorModes(hwc2_device_t *device, hwc2_display_t display,
                      uint32_t *out_num_modes, int32_t *out_modes) {
  ALOGV("GetColorModes");
  if (out_num_modes == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const std::vector<ColorMode> modes = display_result->Get().GetColorModes();
  if (out_modes == nullptr) {
    *out_num_modes = static_cast<uint32_t>(modes.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_modes = std::min<uint32_t>(
      *out_num_modes, static_cast<uint32_t>(modes.size()));
  for (uint32_t i = 0; i < num_modes; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_modes[i] = static_cast<int32_t>(modes[i]);
  }
  *out_num_modes = num_modes;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayAttribute(hwc2_device_t *device, hwc2_display_t display,
                            hwc2_config_t config, int32_t attribute,
                            int32_t *out_value) {
  ALOGV("GetDisplayAttribute");
  if (out_value == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &idisplay = display_result->Get();
  const auto *hwc_config = idisplay.GetConfig(static_cast<ConfigId>(config));
  if (hwc_config == nullptr) {
    ALOGE("Could not find mode #%u", config);
    return ToHwc2Error(HWC2::Error::BadConfig);
  }

  int32_t mm_width = -1;
  int32_t mm_height = -1;
  std::tie(mm_width, mm_height) = idisplay.GetDisplayBoundsMm();
  std::optional<std::pair<float, float>> dpi_inches;

  if (mm_width > 0) {
    constexpr float kMmPerInch = 25.4F;
    const float dpi_x = float(hwc_config->mode.GetRawMode().hdisplay) *
                        kMmPerInch / float(mm_width);
    const float dpi_y = mm_height <= 0
                            ? dpi_x
                            : float(hwc_config->mode.GetRawMode().vdisplay) *
                                  kMmPerInch / float(mm_height);
    dpi_inches = std::make_pair(dpi_x, dpi_y);
  }

  constexpr int kLegacyDpiUnit = 1000;
  switch (static_cast<HWC2::Attribute>(attribute)) {
    case HWC2::Attribute::Width:
      *out_value = static_cast<int32_t>(hwc_config->mode.GetRawMode().hdisplay);
      break;
    case HWC2::Attribute::Height:
      *out_value = static_cast<int32_t>(hwc_config->mode.GetRawMode().vdisplay);
      break;
    case HWC2::Attribute::VsyncPeriod:
      *out_value = static_cast<int32_t>(hwc_config->mode.GetVSyncPeriodNs());
      break;
    case HWC2::Attribute::DpiX:
      if (!dpi_inches) {
        // Leave *out_value != -1 so composer@2.4 HwcHalImpl preserves
        // Error::UNSUPPORTED instead of rewriting it to BAD_PARAMETER.
        *out_value = 0;
        return ToHwc2Error(HWC2::Error::Unsupported);
      }
      *out_value = static_cast<int32_t>(dpi_inches->first * kLegacyDpiUnit);
      break;
    case HWC2::Attribute::DpiY:
      if (!dpi_inches) {
        *out_value = 0;
        return ToHwc2Error(HWC2::Error::Unsupported);
      }
      *out_value = static_cast<int32_t>(dpi_inches->second * kLegacyDpiUnit);
      break;
    case HWC2::Attribute::ConfigGroup:
      /* Despite ConfigGroup being part of HWC2.4, framework can request it even
       * when composer@2.1 is used. */
      *out_value = static_cast<int32_t>(hwc_config->group_id);
      break;
    default:
      *out_value = -1;
      return ToHwc2Error(HWC2::Error::BadParameter);
  }
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayConfigs(hwc2_device_t *device, hwc2_display_t display,
                          uint32_t *out_num_configs,
                          hwc2_config_t *out_configs) {
  ALOGV("GetDisplayConfigs");
  if (out_num_configs == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto configs = display_result->Get().GetDisplayConfigs();
  if (out_configs == nullptr) {
    *out_num_configs = static_cast<uint32_t>(configs.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_configs = std::min<uint32_t>(
      *out_num_configs, static_cast<uint32_t>(configs.size()));
  for (uint32_t i = 0; i < num_configs; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_configs[i] = static_cast<hwc2_config_t>(configs[i].id);
  }
  *out_num_configs = num_configs;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayName(hwc2_device_t *device, hwc2_display_t display,
                       uint32_t *out_size, char *out_name) {
  ALOGV("GetDisplayName");
  if (out_size == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const std::string name_str = display_result->Get().GetDisplayName();
  if (out_name == nullptr) {
    *out_size = static_cast<uint32_t>(name_str.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t copy_size = std::min<uint32_t>(
      static_cast<uint32_t>(name_str.size()), *out_size);
  if (copy_size > 0) {
    memcpy(out_name, name_str.data(), copy_size);
  }
  *out_size = copy_size;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetColorModeWithRenderIntent(hwc2_device_t *device,
                                     hwc2_display_t display, int32_t mode,
                                     int32_t intent) {
  ALOGV("SetColorModeWithRenderIntent");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  if (mode < static_cast<int32_t>(ColorMode::kNative) ||
      mode > static_cast<int32_t>(ColorMode::kDisplayBt2020)) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  switch (intent) {
    case HAL_RENDER_INTENT_COLORIMETRIC:
    case HAL_RENDER_INTENT_TONE_MAP_COLORIMETRIC:
      break;
    case HAL_RENDER_INTENT_ENHANCE:
    case HAL_RENDER_INTENT_TONE_MAP_ENHANCE:
      return ToHwc2Error(HWC2::Error::Unsupported);
    default:
      if (intent != static_cast<int32_t>(kVendorBoostedRenderIntent)) {
        return ToHwc2Error(HWC2::Error::BadParameter);
      }
      break;
  }

  auto &idisplay = display_result->Get();
  const auto requested_mode = static_cast<ColorMode>(mode);
  const auto supported_modes = idisplay.GetColorModes();
  if (std::find(supported_modes.begin(), supported_modes.end(),
                requested_mode) == supported_modes.end()) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  idisplay.SetColorMode(requested_mode, static_cast<ui::RenderIntent>(intent));
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetColorMode(hwc2_device_t *device, hwc2_display_t display,
                     int32_t mode) {
  ALOGV("SetColorMode");
  return SetColorModeWithRenderIntent(device, display, mode,
                                      HAL_RENDER_INTENT_COLORIMETRIC);
}

int32_t SetColorTransform(hwc2_device_t *device, hwc2_display_t display,
                          const float *matrix, int32_t hint) {
  ALOGV("SetColorTransform");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  if (hint < HAL_COLOR_TRANSFORM_IDENTITY ||
      hint > HAL_COLOR_TRANSFORM_CORRECT_TRITANOPIA) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  // Do not reject non-identity/non-arbitrary hints (e.g. GRAYSCALE,
  // VALUE_INVERSE, CORRECT_*): per hwcomposer2.h, HWC2_ERROR_UNSUPPORTED is
  // not a valid return code for setColorTransform, hint is only an optional
  // optimization hint, and the client always supplies the 4x4 matrix.
  // if (hint != HAL_COLOR_TRANSFORM_ARBITRARY_MATRIX &&
  //     hint != HAL_COLOR_TRANSFORM_IDENTITY) {
  //   return ToHwc2Error(HWC2::Error::Unsupported);
  // }

  auto &idisplay = display_result->Get();
  if (hint == HAL_COLOR_TRANSFORM_IDENTITY) {
    idisplay.SetColorTransformMatrix(kIdentityMatrix);
    return ToHwc2Error(HWC2::Error::None);
  }

  if (matrix == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  HalColorTransformMatrix ctm = kIdentityMatrix;
  memcpy(ctm.data(), matrix, ctm.size() * sizeof(float));
  idisplay.SetColorTransformMatrix(ctm);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetOutputBuffer(hwc2_device_t *device, hwc2_display_t display,
                        buffer_handle_t buffer, int32_t release_fence) {
  ALOGV("SetOutputBuffer");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  if (idisplay.GetDisplayType() != HwcDisplay::DisplayType::kVirtual) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  if (buffer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  auto hwc2display = GetHwc2DeviceDisplay(idisplay);
  if (!hwc2display->output_buffer_cache) {
    hwc2display->output_buffer_cache = std::make_shared<Hwc2BufferCache>();
  }

  // Unlike setClientTarget/setLayerBuffer, the caller retains ownership of
  // release_fence in setOutputBuffer and closes it when this call returns.
  auto hwc_buffer = hwc2display->output_buffer_cache->HandleNextBuffer(
      idisplay, buffer, MakeSharedFd(DupFd(release_fence)));
  if (!hwc_buffer) {
    ALOGE("Failed to process virtual display output buffer");
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  if (!idisplay.SetWritebackBuffer(*hwc_buffer)) {
    ALOGE("Failed to set virtual display writeback buffer");
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  return ToHwc2Error(HWC2::Error::None);
}

int32_t AcceptDisplayChanges(hwc2_device_t *device, hwc2_display_t display) {
  ALOGV("AcceptDisplayChanges");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto hwc2display = GetHwc2DeviceDisplay(idisplay);
  if (!hwc2display->validated) {
    return ToHwc2Error(HWC2::Error::NotValidated);
  }

  idisplay.AcceptValidatedComposition();
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetHdrCapabilities(hwc2_device_t *device, hwc2_display_t display,
                           uint32_t *out_num_types, int32_t *out_types,
                           float *out_max_luminance,
                           float *out_max_average_luminance,
                           float *out_min_luminance) {
  ALOGV("GetHdrCapabilities");
  if (out_num_types == nullptr || out_max_luminance == nullptr ||
      out_max_average_luminance == nullptr || out_min_luminance == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  *out_max_luminance = 0.0F;
  *out_max_average_luminance = 0.0F;
  *out_min_luminance = 0.0F;

  std::vector<ui::Hdr> temp_types;
  display_result->Get().GetHdrCapabilities(&temp_types, out_max_luminance,
                                           out_max_average_luminance,
                                           out_min_luminance);

  std::vector<int32_t> hwc2_types;
  hwc2_types.reserve(temp_types.size());
  for (auto t : temp_types) {
    switch (t) {
      case ui::Hdr::DOLBY_VISION:
        hwc2_types.push_back(HAL_HDR_DOLBY_VISION);
        break;
      case ui::Hdr::HDR10:
        hwc2_types.push_back(HAL_HDR_HDR10);
        break;
      case ui::Hdr::HLG:
        hwc2_types.push_back(HAL_HDR_HLG);
        break;
      case ui::Hdr::HDR10_PLUS:
        hwc2_types.push_back(HAL_HDR_HDR10_PLUS);
        break;
      default:
        break;
    }
  }

  if (out_types == nullptr) {
    *out_num_types = static_cast<uint32_t>(hwc2_types.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_types = std::min<uint32_t>(
      *out_num_types, static_cast<uint32_t>(hwc2_types.size()));
  for (uint32_t i = 0; i < num_types; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_types[i] = hwc2_types[i];
  }
  *out_num_types = num_types;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetReleaseFences(hwc2_device_t *device, hwc2_display_t display,
                         uint32_t *out_num_elements, hwc2_layer_t *out_layers,
                         int32_t *out_fences) {
  ALOGV("GetReleaseFences");
  if (out_num_elements == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto hwc2display = GetHwc2DeviceDisplay(display_result->Get());
  const auto &release_fences = hwc2display->release_fences;

  if (out_layers == nullptr || out_fences == nullptr) {
    *out_num_elements = static_cast<uint32_t>(release_fences.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_elements = std::min<uint32_t>(
      *out_num_elements, static_cast<uint32_t>(release_fences.size()));
  for (uint32_t i = 0; i < num_elements; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_layers[i] = static_cast<hwc2_layer_t>(release_fences[i].first);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_fences[i] = DupFd(release_fences[i].second);
  }

  *out_num_elements = num_elements;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetPowerMode(hwc2_device_t *device, hwc2_display_t display,
                     int32_t mode) {
  ALOGV("SetPowerMode");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const auto display_handle = static_cast<DisplayHandle>(display);

  constexpr int32_t kPowerModeOnSuspend = 4;
  HwcDisplay::PowerMode hwc_mode = HwcDisplay::PowerMode::kOn;
  switch (mode) {
    case HWC2_POWER_MODE_OFF:
      hwc_mode = HwcDisplay::PowerMode::kOff;
      break;
    case HWC2_POWER_MODE_ON:
      hwc_mode = HwcDisplay::PowerMode::kOn;
      break;
    case HWC2_POWER_MODE_DOZE:
      hwc_mode = HwcDisplay::PowerMode::kDoze;
      break;
    case HWC2_POWER_MODE_DOZE_SUSPEND:
      hwc_mode = HwcDisplay::PowerMode::kDozeSuspend;
      break;
    case kPowerModeOnSuspend:
      hwc_mode = HwcDisplay::PowerMode::kSuspend;
      break;
    default:
      ALOGE("Incorrect power mode value (%d)", mode);
      return ToHwc2Error(HWC2::Error::BadParameter);
  }

  bool commit_required = false;
  if (hwc_mode == HwcDisplay::PowerMode::kOff) {
    commit_required = true;
  } else {
    auto display_result = hwc->GetConstDisplay(display_handle);
    if (!display_result) {
      return ToHwc2Error(HWC2::Error::BadDisplay);
    }
    if (!display_result->Get().GetDisplayEnabled()) {
      commit_required = true;
    }
  }

  if (commit_required) {
    hwc->WaitForCompletionAndStopEarlyBootAnimation();
  }

  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(display_handle);
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  return DisplayErrorToHwc2(display_result->Get().SetPowerMode(hwc_mode));
}

int32_t SetVsyncEnabled(hwc2_device_t *device, hwc2_display_t display,
                        int32_t enabled) {
  ALOGV("SetVsyncEnabled");
  if (enabled != HWC2_VSYNC_ENABLE && enabled != HWC2_VSYNC_DISABLE) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  display_result->Get().SetVsyncCallbacksEnabled(enabled == HWC2_VSYNC_ENABLE);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t ValidateDisplay(hwc2_device_t *device, hwc2_display_t display,
                        uint32_t *out_num_types, uint32_t *out_num_requests) {
  ATRACE_CALL();
  ALOGV("ValidateDisplay");
  if (out_num_types == nullptr || out_num_requests == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  hwc->WaitForCompletionAndStopEarlyBootAnimation();

  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  const auto display_handle = static_cast<DisplayHandle>(display);
  auto display_result = hwc->GetMutableDisplay(display_handle);
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto hwc2display = GetHwc2DeviceDisplay(idisplay);

  auto validate_result = idisplay.ValidateStagedComposition();
  hwc2display->changed_layers = std::move(validate_result.changed_layers);
  hwc2display->punch_out_layers = std::move(validate_result.punch_out_layers);
  hwc2display->validated = true;

  hwc->ClearMustValidateDisplay(display_handle);

  *out_num_types = static_cast<uint32_t>(hwc2display->changed_layers.size());
  *out_num_requests = static_cast<uint32_t>(
      hwc2display->punch_out_layers.size());

  return ToHwc2Error(*out_num_types > 0 ? HWC2::Error::HasChanges
                                        : HWC2::Error::None);
}

int32_t GetChangedCompositionTypes(hwc2_device_t *device,
                                   hwc2_display_t display,
                                   uint32_t *out_num_elements,
                                   hwc2_layer_t *out_layers,
                                   int32_t *out_types) {
  ALOGV("GetChangedCompositionTypes");
  if (out_num_elements == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto hwc2display = GetHwc2DeviceDisplay(display_result->Get());
  if (!hwc2display->validated) {
    return ToHwc2Error(HWC2::Error::NotValidated);
  }

  const auto &changed_layers = hwc2display->changed_layers;
  if (out_layers == nullptr || out_types == nullptr) {
    *out_num_elements = static_cast<uint32_t>(changed_layers.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_elements = std::min<uint32_t>(
      *out_num_elements, static_cast<uint32_t>(changed_layers.size()));
  for (uint32_t i = 0; i < num_elements; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_layers[i] = static_cast<hwc2_layer_t>(changed_layers[i].first);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_types[i] = ToHwc2Composition(changed_layers[i].second);
  }

  *out_num_elements = num_elements;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t PresentDisplay(hwc2_device_t *device, hwc2_display_t display,
                       int32_t *out_present_fence) {
  ATRACE_CALL();
  ALOGV("PresentDisplay");
  if (out_present_fence == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  *out_present_fence = -1;

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  hwc->WaitForCompletionAndStopEarlyBootAnimation();

  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  const auto display_handle = static_cast<DisplayHandle>(display);
  auto display_result = hwc->GetMutableDisplay(display_handle);
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto hwc2display = GetHwc2DeviceDisplay(idisplay);

  if (!hwc2display->validated || hwc->GetMustValidateDisplay(display_handle)) {
    return ToHwc2Error(HWC2::Error::NotValidated);
  }

  SharedFd out_fence;
  hwc2display->release_fences.clear();

  if (!idisplay.PresentStagedComposition(std::nullopt, out_fence,
                                         hwc2display->release_fences)) {
    ALOGE("Failed to present display %" PRId64, display_handle);
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  *out_present_fence = DupFd(out_fence);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetActiveConfigWithConstraints(
    hwc2_device_t *device, hwc2_display_t display, hwc2_config_t config,
    hwc_vsync_period_change_constraints_t *vsync_period_change_constraints,
    hwc_vsync_period_change_timeline_t *out_timeline) {
  ALOGV("SetActiveConfigWithConstraints");
  if (vsync_period_change_constraints == nullptr || out_timeline == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  hwc->WaitForCompletionAndStopEarlyBootAnimation();

  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  const auto config_id = static_cast<ConfigId>(config);
  const HwcDisplayConfig *current_config = idisplay.GetCurrentConfig();
  const HwcDisplayConfig *next_config = idisplay.GetConfig(config_id);
  if (next_config == nullptr) {
    return ToHwc2Error(HWC2::Error::BadConfig);
  }

  const bool seamless_required =
      vsync_period_change_constraints->seamlessRequired != 0;
  if (seamless_required && !idisplay.IsSeamlessConfigAllowed(*next_config)) {
    return ToHwc2Error(HWC2::Error::SeamlessNotAllowed);
  }

  /* Client framebuffer management:
   * https://source.android.com/docs/core/graphics/framebuffer-mgmt
   */
  const bool same_resolution = current_config != nullptr &&
                               current_config->mode.SameSize(next_config->mode);
  if (!same_resolution) {
    auto &client_layer = idisplay.GetClientLayer();
    GetHwc2BufferCache(client_layer)->Clear();
  }

  // Always try to queue a seamless commit first to reduce jank and flicker,
  // falling back to a blocking full modeset when allowed.
  QueuedConfigTiming out_timing{};
  auto error = idisplay.QueueConfig(
      config_id, vsync_period_change_constraints->desiredTimeNanos,
      &out_timing);

  if (error == HwcDisplay::ConfigError::kNone) {
    out_timeline->newVsyncAppliedTimeNanos = out_timing.new_vsync_time_ns;
    out_timeline->refreshTimeNanos = out_timing.refresh_time_ns;
    out_timeline->refreshRequired = 1U;
  } else if (error == HwcDisplay::ConfigError::kSeamlessNotAllowed &&
             !seamless_required) {
    error = idisplay.SetConfig(config_id);
    out_timeline->newVsyncAppliedTimeNanos =
        ResourceManager::GetTimeMonotonicNs();
    out_timeline->refreshTimeNanos = 0;
    out_timeline->refreshRequired = 0U;
  }

  return ConfigErrorToHwc2(error);
}

int32_t SetActiveConfig(hwc2_device_t *device, hwc2_display_t display,
                        hwc2_config_t config) {
  ALOGV("SetActiveConfig");
  hwc_vsync_period_change_constraints_t constraints = {
      .desiredTimeNanos = ResourceManager::GetTimeMonotonicNs(),
      .seamlessRequired = 0U,
  };
  hwc_vsync_period_change_timeline_t timeline{};
  return SetActiveConfigWithConstraints(device, display, config, &constraints,
                                        &timeline);
}

int32_t GetReadbackBufferAttributes(hwc2_device_t *device,
                                    hwc2_display_t display, int32_t *out_format,
                                    int32_t *out_dataspace) {
  ALOGV("GetReadbackBufferAttributes");
  if (out_format == nullptr || out_dataspace == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto readback_attrs = display_result->Get()
                                  .GetWritebackBufferAttributes();
  if (!readback_attrs) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  *out_format = ToHwc2PixelFormat(readback_attrs->format);
  *out_dataspace = ToHwc2Dataspace(readback_attrs->colorspace);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetReadbackBuffer(hwc2_device_t *device, hwc2_display_t display,
                          buffer_handle_t buffer, int32_t release_fence) {
  ALOGV("SetReadbackBuffer");
  // Composer@2.2 HwcHalImpl transfers release_fence ownership unconditionally
  // via unique_fd::release().
  SharedFd fence = MakeSharedFd(release_fence);

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  if (idisplay.GetDisplayType() == HwcDisplay::DisplayType::kVirtual) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  if (buffer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  auto *bi_getter = BufferInfoGetter::GetInstance();
  if (bi_getter == nullptr) {
    return ToHwc2Error(HWC2::Error::NoResources);
  }

  auto bi = bi_getter->GetBoInfo(buffer);
  if (!bi.has_value()) {
    ALOGE("Failed to get BufferInfo for readback buffer");
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  HwcLayer::Buffer wb_buffer{
      .bi = *bi,
      .fb = ImportFb(idisplay, *bi),
      .fence = std::move(fence),
  };
  if (!idisplay.SetWritebackBuffer(wb_buffer)) {
    ALOGE("Failed to set readback writeback buffer");
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetReadbackBufferFence(hwc2_device_t *device, hwc2_display_t display,
                               int32_t *out_fence) {
  ALOGV("GetReadbackBufferFence");
  if (out_fence == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  *out_fence = -1;

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  SharedFd fence = display_result->Get().TakeWritebackBufferFence();
  if (!fence) {
    ALOGE("Failed to get readback buffer fence");
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  *out_fence = DupFd(fence);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayBrightnessSupport(hwc2_device_t *device,
                                    hwc2_display_t display, bool *out_support) {
  ALOGV("GetDisplayBrightnessSupport");
  if (out_support == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  *out_support = display_result->Get().HasBacklight();
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetDisplayBrightness(hwc2_device_t *device, hwc2_display_t display,
                             float brightness) {
  ALOGV("SetDisplayBrightness");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  if (!idisplay.HasBacklight()) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  if (std::isnan(brightness) || brightness > 1.0F ||
      (brightness < 0.0F && brightness != -1.0F)) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  if (!idisplay.SetBrightness(brightness)) {
    return ToHwc2Error(HWC2::Error::NoResources);
  }
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetRenderIntents(hwc2_device_t *device, hwc2_display_t display,
                         int32_t mode, uint32_t *out_num_intents,
                         int32_t *out_intents) {
  ALOGV("GetRenderIntents");
  if (out_num_intents == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  if (mode < static_cast<int32_t>(ColorMode::kNative) ||
      mode > static_cast<int32_t>(ColorMode::kDisplayBt2020)) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  const auto intents = display_result->Get().GetRenderIntents(
      static_cast<ColorMode>(mode));
  if (out_intents == nullptr) {
    *out_num_intents = static_cast<uint32_t>(intents.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_intents = std::min<uint32_t>(
      *out_num_intents, static_cast<uint32_t>(intents.size()));
  for (uint32_t i = 0; i < num_intents; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_intents[i] = static_cast<int32_t>(intents[i]);
  }
  *out_num_intents = num_intents;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayIdentificationData(hwc2_device_t *device,
                                     hwc2_display_t display, uint8_t *out_port,
                                     uint32_t *out_data_size,
                                     uint8_t *out_data) {
  ALOGV("GetDisplayIdentificationData");
  if (out_port == nullptr || out_data_size == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &idisplay = display_result->Get();
  const auto edid = idisplay.GetRawEdid();
  if (edid.empty()) {
    return ToHwc2Error(HWC2::Error::Unsupported);
  }

  *out_port = idisplay.GetPort();

  if (out_data == nullptr) {
    *out_data_size = static_cast<uint32_t>(edid.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t copy_size = std::min<uint32_t>(
      *out_data_size, static_cast<uint32_t>(edid.size()));
  if (copy_size > 0) {
    memcpy(out_data, edid.data(), copy_size);
  }
  *out_data_size = copy_size;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayCapabilities(hwc2_device_t *device, hwc2_display_t display,
                               uint32_t *out_num_capabilities,
                               uint32_t *out_capabilities) {
  ALOGV("GetDisplayCapabilities");
  if (out_num_capabilities == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &idisplay = display_result->Get();
  std::vector<uint32_t> caps;
  if (idisplay.SkipsClientColorTransform()) {
    caps.push_back(HWC2_DISPLAY_CAPABILITY_SKIP_CLIENT_COLOR_TRANSFORM);
  }
  if (!idisplay.IsInHeadlessMode() &&
      idisplay.GetPipe().device->GetBackend().SupportsDoze()) {
    caps.push_back(HWC2_DISPLAY_CAPABILITY_DOZE);
  }
  if (idisplay.HasBacklight()) {
    caps.push_back(HWC2_DISPLAY_CAPABILITY_BRIGHTNESS);
  }

  if (out_capabilities == nullptr) {
    *out_num_capabilities = static_cast<uint32_t>(caps.size());
    return ToHwc2Error(HWC2::Error::None);
  }

  const uint32_t num_caps = std::min<uint32_t>(
      *out_num_capabilities, static_cast<uint32_t>(caps.size()));
  for (uint32_t i = 0; i < num_caps; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    out_capabilities[i] = caps[i];
  }
  *out_num_capabilities = num_caps;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayConnectionType(hwc2_device_t *device, hwc2_display_t display,
                                 uint32_t *out_connection_type) {
  ALOGV("GetDisplayConnectionType");
  if (out_connection_type == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  switch (display_result->Get().GetDisplayType()) {
    case HwcDisplay::DisplayType::kVirtual:
      return ToHwc2Error(HWC2::Error::BadDisplay);
    case HwcDisplay::DisplayType::kInternal:
      *out_connection_type = HWC2_DISPLAY_CONNECTION_TYPE_INTERNAL;
      break;
    case HwcDisplay::DisplayType::kExternal:
      *out_connection_type = HWC2_DISPLAY_CONNECTION_TYPE_EXTERNAL;
      break;
  }
  return ToHwc2Error(HWC2::Error::None);
}

int32_t GetDisplayVsyncPeriod(hwc2_device_t *device, hwc2_display_t display,
                              hwc2_vsync_period_t *out_vsync_period) {
  ALOGV("GetDisplayVsyncPeriod");
  if (out_vsync_period == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &idisplay = display_result->Get();
  // Return the vsync period currently committed to KMS. Fall back to the last
  // requested config if the current config was invalidated during link-status
  // recovery.
  const HwcDisplayConfig *config = idisplay.GetCurrentConfig();
  if (config == nullptr) {
    config = idisplay.GetLastRequestedConfig();
  }
  if (config == nullptr) {
    return ToHwc2Error(HWC2::Error::BadConfig);
  }

  *out_vsync_period = static_cast<hwc2_vsync_period_t>(
      config->mode.GetVSyncPeriodNs());
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetAutoLowLatencyMode(hwc2_device_t *device, hwc2_display_t display,
                              bool /*on*/) {
  ALOGV("SetAutoLowLatencyMode");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  if (!hwc->GetConstDisplay(static_cast<DisplayHandle>(display))) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  return ToHwc2Error(HWC2::Error::Unsupported);
}

int32_t GetSupportedContentTypes(hwc2_device_t *device, hwc2_display_t display,
                                 uint32_t *out_num_supported_content_types,
                                 uint32_t * /*out_supported_content_types*/) {
  ALOGV("GetSupportedContentTypes");
  if (out_num_supported_content_types == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  if (!hwc->GetConstDisplay(static_cast<DisplayHandle>(display))) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  *out_num_supported_content_types = 0;
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetContentType(hwc2_device_t *device, hwc2_display_t display,
                       int32_t content_type) {
  ALOGV("SetContentType");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  if (!hwc->GetConstDisplay(static_cast<DisplayHandle>(display))) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  if (content_type < HWC2_CONTENT_TYPE_NONE ||
      content_type > HWC2_CONTENT_TYPE_GAME) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  if (content_type == HWC2_CONTENT_TYPE_NONE) {
    return ToHwc2Error(HWC2::Error::None);
  }

  return ToHwc2Error(HWC2::Error::Unsupported);
}

int32_t GetClientTargetProperty(
    hwc2_device_t *device, hwc2_display_t display,
    hwc_client_target_property_t *out_client_target_property) {
  ALOGV("GetClientTargetProperty");
  if (out_client_target_property == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto hwc2display = GetHwc2DeviceDisplay(idisplay);
  if (!hwc2display->validated) {
    return ToHwc2Error(HWC2::Error::NotValidated);
  }

  out_client_target_property->pixelFormat = ToHwc2PixelFormat(
      idisplay.GetClientTargetFormat());
  out_client_target_property->dataspace = ToHwc2ClientTargetDataspace(
      idisplay.GetColorMode());
  return ToHwc2Error(HWC2::Error::None);
}

/* Layer functions */

int32_t SetLayerBlendMode(hwc2_device_t *device, hwc2_display_t display,
                          hwc2_layer_t layer, int32_t mode) {
  ALOGV("SetLayerBlendMode");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  BufferBlendMode blend_mode = BufferBlendMode::kUndefined;
  switch (static_cast<HWC2::BlendMode>(mode)) {
    case HWC2::BlendMode::None:
      blend_mode = BufferBlendMode::kNone;
      break;
    case HWC2::BlendMode::Premultiplied:
      blend_mode = BufferBlendMode::kPreMult;
      break;
    case HWC2::BlendMode::Coverage:
      blend_mode = BufferBlendMode::kCoverage;
      break;
    default:
      ALOGE("Unknown blending mode b=%d", mode);
      return ToHwc2Error(HWC2::Error::BadParameter);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.blend_mode = blend_mode;
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerBuffer(hwc2_device_t *device, hwc2_display_t display,
                       hwc2_layer_t layer, buffer_handle_t buffer,
                       int32_t acquire_fence) {
  ALOGV("SetLayerBuffer");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  const std::scoped_lock lock(hwc->GetResMan().GetMainLock());
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto &idisplay = display_result->Get();
  auto *ilayer = idisplay.get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  if (buffer == nullptr) {
    (void)MakeSharedFd(acquire_fence);
    GetHwc2BufferCache(*ilayer)->Clear();
    ilayer->InvalidateBuffer();
    return ToHwc2Error(HWC2::Error::None);
  }

  if (ilayer->GetSfType() == CompositionType::kSolidColor) {
    (void)MakeSharedFd(acquire_fence);
    return ToHwc2Error(HWC2::Error::None);
  }

  auto cache = GetHwc2BufferCache(*ilayer);
  auto hwc_buffer = cache->HandleNextBuffer(idisplay, buffer, SharedFd{});
  if (!hwc_buffer) {
    ALOGV("Failed to process layer buffer");
    return ToHwc2Error(HWC2::Error::BadParameter);
  }
  hwc_buffer->fence = MakeSharedFd(acquire_fence);

  HwcLayer::LayerProperties layer_properties;
  layer_properties.buffer = std::move(hwc_buffer);
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerDataspace(hwc2_device_t *device, hwc2_display_t display,
                          hwc2_layer_t layer, int32_t dataspace) {
  ALOGV("SetLayerDataspace");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.colorspace = Hwc2ToColorspace(dataspace);
  layer_properties.color_encoding = Hwc2ToColorEncoding(dataspace);
  layer_properties.sample_range = Hwc2ToSampleRange(dataspace);
  layer_properties.transfer_func = Hwc2ToTransferFunc(dataspace);
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetCursorPosition(hwc2_device_t *device, hwc2_display_t display,
                          hwc2_layer_t layer, int32_t x, int32_t y) {
  ALOGV("SetCursorPosition");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr || ilayer->GetSfType() != CompositionType::kCursor) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  const auto &df = ilayer->GetLayerData().pi.display_frame;
  if (df.i_rect.has_value()) {
    const int32_t width = df.i_rect->right - df.i_rect->left;
    const int32_t height = df.i_rect->bottom - df.i_rect->top;
    HwcLayer::LayerProperties layer_properties;
    layer_properties.display_frame = DstRectInfo{
        .i_rect = IRect{.left = x,
                        .top = y,
                        .right = x + width,
                        .bottom = y + height}};
    ilayer->SetLayerProperties(layer_properties);
  }
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerColor(hwc2_device_t *device, hwc2_display_t display,
                      hwc2_layer_t layer, hwc_color_t color) {
  ALOGV("SetLayerColor");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  constexpr float kMaxU8 = 255.0F;
  HwcLayer::LayerProperties layer_properties;
  layer_properties.solid_color = SolidColor{
      .r = static_cast<float>(color.r) / kMaxU8,
      .g = static_cast<float>(color.g) / kMaxU8,
      .b = static_cast<float>(color.b) / kMaxU8,
      .a = static_cast<float>(color.a) / kMaxU8,
  };
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerFloatColor(hwc2_device_t *device, hwc2_display_t display,
                           hwc2_layer_t layer, hwc_float_color_t color) {
  ALOGV("SetLayerFloatColor");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.solid_color = SolidColor{
      .r = color.r,
      .g = color.g,
      .b = color.b,
      .a = color.a,
  };
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerCompositionType(hwc2_device_t *device, hwc2_display_t display,
                                hwc2_layer_t layer, int32_t type) {
  ALOGV("SetLayerCompositionType");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  switch (static_cast<HWC2::Composition>(type)) {
    case HWC2::Composition::Client:
      layer_properties.composition_type = CompositionType::kClient;
      break;
    case HWC2::Composition::Device:
      layer_properties.composition_type = CompositionType::kDevice;
      break;
    case HWC2::Composition::SolidColor:
      layer_properties.composition_type = CompositionType::kSolidColor;
      break;
    case HWC2::Composition::Cursor:
      layer_properties.composition_type = CompositionType::kCursor;
      break;
    case HWC2::Composition::Sideband:
      return ToHwc2Error(HWC2::Error::Unsupported);
    default:
      ALOGE("Unsupported composition type t=%d", type);
      return ToHwc2Error(HWC2::Error::BadParameter);
  }
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerDisplayFrame(hwc2_device_t *device, hwc2_display_t display,
                             hwc2_layer_t layer, hwc_rect_t frame) {
  ALOGV("SetLayerDisplayFrame");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.display_frame = DstRectInfo{
      .i_rect = IRect{.left = frame.left,
                      .top = frame.top,
                      .right = frame.right,
                      .bottom = frame.bottom}};
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerPlaneAlpha(hwc2_device_t *device, hwc2_display_t display,
                           hwc2_layer_t layer, float alpha) {
  ALOGV("SetLayerPlaneAlpha");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.alpha = alpha;
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerSidebandStream(hwc2_device_t *device, hwc2_display_t display,
                               hwc2_layer_t layer,
                               const native_handle_t * /*stream*/) {
  ALOGV("SetLayerSidebandStream");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &layers = display_result->Get().layers();
  if (layers.find(static_cast<ILayerId>(layer)) == layers.end()) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  return ToHwc2Error(HWC2::Error::Unsupported);
}

int32_t SetLayerSourceCrop(hwc2_device_t *device, hwc2_display_t display,
                           hwc2_layer_t layer, hwc_frect_t crop) {
  ALOGV("SetLayerSourceCrop");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.source_crop = SrcRectInfo{
      .f_rect = FRect{.left = crop.left,
                      .top = crop.top,
                      .right = crop.right,
                      .bottom = crop.bottom}};
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerSurfaceDamage(hwc2_device_t *device, hwc2_display_t display,
                              hwc2_layer_t layer, hwc_region_t damage) {
  ALOGV("SetLayerSurfaceDamage");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  if (damage.numRects > 0 && damage.rects == nullptr) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  HwcLayer::LayerProperties layer_properties{.damage = DamageInfo{}};
  for (size_t i = 0; i < damage.numRects; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto rect = damage.rects[i];
    layer_properties.damage->dmg_rects.emplace_back(
        IRect{.left = rect.left,
              .top = rect.top,
              .right = rect.right,
              .bottom = rect.bottom});
  }
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerTransform(hwc2_device_t *device, hwc2_display_t display,
                          hwc2_layer_t layer, int32_t transform) {
  ALOGV("SetLayerTransform");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  constexpr int32_t kValidTransformMask = HAL_TRANSFORM_FLIP_H |
                                          HAL_TRANSFORM_FLIP_V |
                                          HAL_TRANSFORM_ROT_90;
  if ((transform & ~kValidTransformMask) != 0) {
    return ToHwc2Error(HWC2::Error::BadParameter);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.transform = LayerTransform{
      .hflip = (transform & HAL_TRANSFORM_FLIP_H) != 0,
      .vflip = (transform & HAL_TRANSFORM_FLIP_V) != 0,
      .rotate90 = (transform & HAL_TRANSFORM_ROT_90) != 0,
  };
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerVisibleRegion(hwc2_device_t *device, hwc2_display_t display,
                              hwc2_layer_t layer, hwc_region_t /*visible*/) {
  ALOGV("SetLayerVisibleRegion");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetConstDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  const auto &layers = display_result->Get().layers();
  if (layers.find(static_cast<ILayerId>(layer)) == layers.end()) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  return ToHwc2Error(HWC2::Error::None);
}

int32_t SetLayerZOrder(hwc2_device_t *device, hwc2_display_t display,
                       hwc2_layer_t layer, uint32_t z) {
  ALOGV("SetLayerZOrder");
  DrmHwcTwo *hwc = ToDrmHwcTwo(device);
  auto display_result = hwc->GetMutableDisplay(
      static_cast<DisplayHandle>(display));
  if (!display_result) {
    return ToHwc2Error(HWC2::Error::BadDisplay);
  }

  auto *ilayer = display_result->Get().get_layer(static_cast<ILayerId>(layer));
  if (ilayer == nullptr) {
    return ToHwc2Error(HWC2::Error::BadLayer);
  }

  HwcLayer::LayerProperties layer_properties;
  layer_properties.z_order = z;
  ilayer->SetLayerProperties(layer_properties);
  return ToHwc2Error(HWC2::Error::None);
}

/* Entry point for the HWC2 API */

hwc2_function_pointer_t HookDevGetFunction(struct hwc2_device * /*dev*/,
                                           int32_t descriptor) {
  auto func = static_cast<HWC2::FunctionDescriptor>(descriptor);
  switch (func) {
    // Device functions
    case HWC2::FunctionDescriptor::CreateVirtualDisplay:
      return ToHook<HWC2_PFN_CREATE_VIRTUAL_DISPLAY>(CreateVirtualDisplay);
    case HWC2::FunctionDescriptor::DestroyVirtualDisplay:
      return ToHook<HWC2_PFN_DESTROY_VIRTUAL_DISPLAY>(DestroyVirtualDisplay);
    case HWC2::FunctionDescriptor::Dump:
      return ToHook<HWC2_PFN_DUMP>(Dump);
    case HWC2::FunctionDescriptor::GetMaxVirtualDisplayCount:
      return ToHook<HWC2_PFN_GET_MAX_VIRTUAL_DISPLAY_COUNT>(
          GetMaxVirtualDisplayCount);
    case HWC2::FunctionDescriptor::RegisterCallback:
      return ToHook<HWC2_PFN_REGISTER_CALLBACK>(RegisterCallback);
    case HWC2::FunctionDescriptor::GetDataspaceSaturationMatrix:
      return ToHook<HWC2_PFN_GET_DATASPACE_SATURATION_MATRIX>(
          GetDataspaceSaturationMatrix);

    // Display functions (composer 2.1)
    case HWC2::FunctionDescriptor::AcceptDisplayChanges:
      return ToHook<HWC2_PFN_ACCEPT_DISPLAY_CHANGES>(AcceptDisplayChanges);
    case HWC2::FunctionDescriptor::CreateLayer:
      return ToHook<HWC2_PFN_CREATE_LAYER>(CreateLayer);
    case HWC2::FunctionDescriptor::DestroyLayer:
      return ToHook<HWC2_PFN_DESTROY_LAYER>(DestroyLayer);
    case HWC2::FunctionDescriptor::GetActiveConfig:
      return ToHook<HWC2_PFN_GET_ACTIVE_CONFIG>(GetActiveConfig);
    case HWC2::FunctionDescriptor::GetChangedCompositionTypes:
      return ToHook<HWC2_PFN_GET_CHANGED_COMPOSITION_TYPES>(
          GetChangedCompositionTypes);
    case HWC2::FunctionDescriptor::GetClientTargetSupport:
      return ToHook<HWC2_PFN_GET_CLIENT_TARGET_SUPPORT>(GetClientTargetSupport);
    case HWC2::FunctionDescriptor::GetColorModes:
      return ToHook<HWC2_PFN_GET_COLOR_MODES>(GetColorModes);
    case HWC2::FunctionDescriptor::GetDisplayAttribute:
      return ToHook<HWC2_PFN_GET_DISPLAY_ATTRIBUTE>(GetDisplayAttribute);
    case HWC2::FunctionDescriptor::GetDisplayConfigs:
      return ToHook<HWC2_PFN_GET_DISPLAY_CONFIGS>(GetDisplayConfigs);
    case HWC2::FunctionDescriptor::GetDisplayName:
      return ToHook<HWC2_PFN_GET_DISPLAY_NAME>(GetDisplayName);
    case HWC2::FunctionDescriptor::GetDisplayRequests:
      return ToHook<HWC2_PFN_GET_DISPLAY_REQUESTS>(GetDisplayRequests);
    case HWC2::FunctionDescriptor::GetDisplayType:
      return ToHook<HWC2_PFN_GET_DISPLAY_TYPE>(GetDisplayType);
    case HWC2::FunctionDescriptor::GetDozeSupport:
      return ToHook<HWC2_PFN_GET_DOZE_SUPPORT>(GetDozeSupport);
    case HWC2::FunctionDescriptor::GetHdrCapabilities:
      return ToHook<HWC2_PFN_GET_HDR_CAPABILITIES>(GetHdrCapabilities);
    case HWC2::FunctionDescriptor::GetReleaseFences:
      return ToHook<HWC2_PFN_GET_RELEASE_FENCES>(GetReleaseFences);
    case HWC2::FunctionDescriptor::PresentDisplay:
      return ToHook<HWC2_PFN_PRESENT_DISPLAY>(PresentDisplay);
    case HWC2::FunctionDescriptor::SetActiveConfig:
      return ToHook<HWC2_PFN_SET_ACTIVE_CONFIG>(SetActiveConfig);
    case HWC2::FunctionDescriptor::SetClientTarget:
      return ToHook<HWC2_PFN_SET_CLIENT_TARGET>(SetClientTarget);
    case HWC2::FunctionDescriptor::SetColorMode:
      return ToHook<HWC2_PFN_SET_COLOR_MODE>(SetColorMode);
    case HWC2::FunctionDescriptor::SetColorTransform:
      return ToHook<HWC2_PFN_SET_COLOR_TRANSFORM>(SetColorTransform);
    case HWC2::FunctionDescriptor::SetOutputBuffer:
      return ToHook<HWC2_PFN_SET_OUTPUT_BUFFER>(SetOutputBuffer);
    case HWC2::FunctionDescriptor::SetPowerMode:
      return ToHook<HWC2_PFN_SET_POWER_MODE>(SetPowerMode);
    case HWC2::FunctionDescriptor::SetVsyncEnabled:
      return ToHook<HWC2_PFN_SET_VSYNC_ENABLED>(SetVsyncEnabled);
    case HWC2::FunctionDescriptor::ValidateDisplay:
      return ToHook<HWC2_PFN_VALIDATE_DISPLAY>(ValidateDisplay);

    // Display functions (composer 2.2)
    case HWC2::FunctionDescriptor::GetReadbackBufferAttributes:
      return ToHook<HWC2_PFN_GET_READBACK_BUFFER_ATTRIBUTES>(
          GetReadbackBufferAttributes);
    case HWC2::FunctionDescriptor::SetReadbackBuffer:
      return ToHook<HWC2_PFN_SET_READBACK_BUFFER>(SetReadbackBuffer);
    case HWC2::FunctionDescriptor::GetReadbackBufferFence:
      return ToHook<HWC2_PFN_GET_READBACK_BUFFER_FENCE>(GetReadbackBufferFence);
    case HWC2::FunctionDescriptor::GetRenderIntents:
      return ToHook<HWC2_PFN_GET_RENDER_INTENTS>(GetRenderIntents);
    case HWC2::FunctionDescriptor::SetColorModeWithRenderIntent:
      return ToHook<HWC2_PFN_SET_COLOR_MODE_WITH_RENDER_INTENT>(
          SetColorModeWithRenderIntent);

    // Display functions (composer 2.3)
    case HWC2::FunctionDescriptor::GetDisplayIdentificationData:
      return ToHook<HWC2_PFN_GET_DISPLAY_IDENTIFICATION_DATA>(
          GetDisplayIdentificationData);
    case HWC2::FunctionDescriptor::GetDisplayCapabilities:
      return ToHook<HWC2_PFN_GET_DISPLAY_CAPABILITIES>(GetDisplayCapabilities);
    case HWC2::FunctionDescriptor::GetDisplayBrightnessSupport:
      return ToHook<HWC2_PFN_GET_DISPLAY_BRIGHTNESS_SUPPORT>(
          GetDisplayBrightnessSupport);
    case HWC2::FunctionDescriptor::SetDisplayBrightness:
      return ToHook<HWC2_PFN_SET_DISPLAY_BRIGHTNESS>(SetDisplayBrightness);

    // Display functions (composer 2.4)
    case HWC2::FunctionDescriptor::GetDisplayConnectionType:
      return ToHook<HWC2_PFN_GET_DISPLAY_CONNECTION_TYPE>(
          GetDisplayConnectionType);
    case HWC2::FunctionDescriptor::GetDisplayVsyncPeriod:
      return ToHook<HWC2_PFN_GET_DISPLAY_VSYNC_PERIOD>(GetDisplayVsyncPeriod);
    case HWC2::FunctionDescriptor::SetActiveConfigWithConstraints:
      return ToHook<HWC2_PFN_SET_ACTIVE_CONFIG_WITH_CONSTRAINTS>(
          SetActiveConfigWithConstraints);
    case HWC2::FunctionDescriptor::SetAutoLowLatencyMode:
      return ToHook<HWC2_PFN_SET_AUTO_LOW_LATENCY_MODE>(SetAutoLowLatencyMode);
    case HWC2::FunctionDescriptor::GetSupportedContentTypes:
      return ToHook<HWC2_PFN_GET_SUPPORTED_CONTENT_TYPES>(
          GetSupportedContentTypes);
    case HWC2::FunctionDescriptor::SetContentType:
      return ToHook<HWC2_PFN_SET_CONTENT_TYPE>(SetContentType);
    case HWC2::FunctionDescriptor::GetClientTargetProperty:
      return ToHook<HWC2_PFN_GET_CLIENT_TARGET_PROPERTY>(
          GetClientTargetProperty);

    // Layer functions
    case HWC2::FunctionDescriptor::SetCursorPosition:
      return ToHook<HWC2_PFN_SET_CURSOR_POSITION>(SetCursorPosition);
    case HWC2::FunctionDescriptor::SetLayerBlendMode:
      return ToHook<HWC2_PFN_SET_LAYER_BLEND_MODE>(SetLayerBlendMode);
    case HWC2::FunctionDescriptor::SetLayerBuffer:
      return ToHook<HWC2_PFN_SET_LAYER_BUFFER>(SetLayerBuffer);
    case HWC2::FunctionDescriptor::SetLayerColor:
      return ToHook<HWC2_PFN_SET_LAYER_COLOR>(SetLayerColor);
    case HWC2::FunctionDescriptor::SetLayerFloatColor:
      return ToHook<HWC2_PFN_SET_LAYER_FLOAT_COLOR>(SetLayerFloatColor);
    case HWC2::FunctionDescriptor::SetLayerCompositionType:
      return ToHook<HWC2_PFN_SET_LAYER_COMPOSITION_TYPE>(
          SetLayerCompositionType);
    case HWC2::FunctionDescriptor::SetLayerDataspace:
      return ToHook<HWC2_PFN_SET_LAYER_DATASPACE>(SetLayerDataspace);
    case HWC2::FunctionDescriptor::SetLayerDisplayFrame:
      return ToHook<HWC2_PFN_SET_LAYER_DISPLAY_FRAME>(SetLayerDisplayFrame);
    case HWC2::FunctionDescriptor::SetLayerPlaneAlpha:
      return ToHook<HWC2_PFN_SET_LAYER_PLANE_ALPHA>(SetLayerPlaneAlpha);
    case HWC2::FunctionDescriptor::SetLayerSidebandStream:
      return ToHook<HWC2_PFN_SET_LAYER_SIDEBAND_STREAM>(SetLayerSidebandStream);
    case HWC2::FunctionDescriptor::SetLayerSourceCrop:
      return ToHook<HWC2_PFN_SET_LAYER_SOURCE_CROP>(SetLayerSourceCrop);
    case HWC2::FunctionDescriptor::SetLayerSurfaceDamage:
      return ToHook<HWC2_PFN_SET_LAYER_SURFACE_DAMAGE>(SetLayerSurfaceDamage);
    case HWC2::FunctionDescriptor::SetLayerTransform:
      return ToHook<HWC2_PFN_SET_LAYER_TRANSFORM>(SetLayerTransform);
    case HWC2::FunctionDescriptor::SetLayerVisibleRegion:
      return ToHook<HWC2_PFN_SET_LAYER_VISIBLE_REGION>(SetLayerVisibleRegion);
    case HWC2::FunctionDescriptor::SetLayerZOrder:
      return ToHook<HWC2_PFN_SET_LAYER_Z_ORDER>(SetLayerZOrder);

    case HWC2::FunctionDescriptor::Invalid:
    default:
      return nullptr;
  }
}

}  // namespace

static int HookDevOpen(const struct hw_module_t *module, const char *name,
                       struct hw_device_t **dev) {
  if (strcmp(name, HWC_HARDWARE_COMPOSER) != 0) {
    ALOGE("Invalid module name- %s", name);
    return -EINVAL;
  }

  auto ctx = std::make_unique<Drmhwc2Device>();
  if (!ctx) {
    ALOGE("Failed to allocate DrmHwcTwo");
    return -ENOMEM;
  }

  ctx->common.tag = HARDWARE_DEVICE_TAG;
  ctx->common.version = HWC_DEVICE_API_VERSION_2_0;
  ctx->common.close = HookDevClose;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast)
  ctx->common.module = (hw_module_t *)module;
  ctx->getCapabilities = HookDevGetCapabilities;
  ctx->getFunction = HookDevGetFunction;

  *dev = &ctx.release()->common;

  return 0;
}

}  // namespace android::drm_hwcomposer

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static struct hw_module_methods_t hwc2_module_methods = {
    .open = android::drm_hwcomposer::HookDevOpen,
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = HARDWARE_MODULE_API_VERSION(2, 0),
    .id = HWC_HARDWARE_MODULE_ID,
    .name = "DrmHwcTwo module",
    .author = "The Android Open Source Project",
    .methods = &hwc2_module_methods,
    .dso = nullptr,
    .reserved = {0},
};
