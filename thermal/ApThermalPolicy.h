/* SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 The LineageOS Project
 */
#pragma once

#include <aidl/android/hardware/thermal/CoolingDevice.h>
#include <aidl/android/hardware/thermal/Temperature.h>
#include <aidl/android/hardware/thermal/TemperatureThreshold.h>
#include <android-base/unique_fd.h>

#include <array>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

namespace aidl::android::hardware::thermal {

// Board-temperature policy, separate from the die TMU governor.
class ApThermalPolicy {
  public:
    ~ApThermalPolicy();
    bool initialize();
    bool enabled() const { return enabled_; }
    bool update();
    bool getTemperature(Temperature* out) const;
    CoolingDevice getCoolingDevice() const;
    bool hasGpuPolicy() const { return gpuRequest_.get() >= 0; }
    CoolingDevice getGpuCoolingDevice() const;
    bool hasChargingPolicy() const { return chargingRequest_.get() >= 0; }
    CoolingDevice getChargingCoolingDevice() const;
    bool hasDisplayPolicy() const { return displayRequest_.get() >= 0; }
    CoolingDevice getDisplayCoolingDevice() const;
    const TemperatureThreshold& getThreshold() const { return threshold_; }

  private:
    bool setCpuLimit(size_t level);
    bool setGpuLimit(size_t level);
    bool setChargingLimit(size_t level);
    bool setDisplayLimit(size_t level);
    bool updateChargingLimit(int ap);
    void setUnavailable();

    bool enabled_ = false;
    std::string path_;
    int firstTrip_ = 0;
    int skinOffset_ = 0;
    int displayFirstTrip_ = 0;
    std::array<::android::base::unique_fd, 2> cpuRequests_;
    std::array<int, 2> cpuMax_ = {1586000, 1586000};
    ::android::base::unique_fd gpuRequest_;
    ::android::base::unique_fd chargingRequest_;
    ::android::base::unique_fd displayRequest_;
    std::deque<int> samples_;
    int64_t lastSampleMs_ = 0;
    size_t level_ = 0;
    size_t gpuLevel_ = 0;
    size_t chargingLevel_ = 0;
    size_t displayLevel_ = 0;
    int appliedLevel_ = -1;
    int appliedGpuLevel_ = -1;
    int appliedChargingLevel_ = -1;
    int appliedDisplayLevel_ = -1;
    TemperatureThreshold threshold_;

    mutable std::mutex mutex_;
    bool available_ = false;
    Temperature temperature_;
    CoolingDevice coolingDevice_;
    CoolingDevice gpuCoolingDevice_;
    CoolingDevice chargingCoolingDevice_;
    CoolingDevice displayCoolingDevice_;
};

}  // namespace aidl::android::hardware::thermal
