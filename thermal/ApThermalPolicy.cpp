/* SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 The LineageOS Project
 */
#include "ApThermalPolicy.h"
#include "Policy.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <numeric>

namespace aidl::android::hardware::thermal {
namespace {

// CPUFreqMax tables from the Exynos 7870 AP clock table. Temperatures are AP
// (board thermistor) deci-Celsius.
constexpr std::array<int32_t, 7> kCpuLimits = {
        -1, 1586000, 1482000, 1352000, 1144000, 1014000, 902000};
// The Exynos 7870 kernel does not expose the Mali thermal cap attribute. Keep
// the values for the shared code path; the GPU policy disables itself on ENOENT.
constexpr std::array<int32_t, 4> kGpuLimits = {0, 756, 548, 449};
// The Exynos 7870 panel driver does not expose a thermal brightness cap.
constexpr std::array<int32_t, 2> kDisplayLimits = {0, 224};
using policy::kTripStep;
// Fixed-window AP filtering, sampled by the HAL at 2 s.
constexpr size_t kWindowSize = 15;
constexpr int64_t kResetAfterMs = 10000;
constexpr size_t kSeverityCount = static_cast<size_t>(ThrottlingSeverity::SHUTDOWN) + 1;

int64_t bootTimeMs() {
    timespec time{};
    if (clock_gettime(CLOCK_BOOTTIME, &time) != 0) return -1;
    return static_cast<int64_t>(time.tv_sec) * 1000 + time.tv_nsec / 1000000;
}

bool readValue(const std::string& path, int* value) {
    std::string text;
    return ::android::base::ReadFileToString(path, &text) &&
            ::android::base::ParseInt(::android::base::Trim(text), value) && *value > 0;
}

bool readTemperature(const std::string& path, int* value) {
    std::string text;
    return ::android::base::ReadFileToString(path, &text) &&
            ::android::base::ParseInt(::android::base::Trim(text), value) &&
            *value >= -200 && *value <= 900;
}

bool writeValue(int fd, const std::string& value) {
    return TEMP_FAILURE_RETRY(pwrite(fd, value.data(), value.size(), 0)) ==
            static_cast<ssize_t>(value.size());
}

ThrottlingSeverity severityForLevel(size_t level) {
    if (level == 0) return ThrottlingSeverity::NONE;
    // Group successive stock CPU caps into Android's coarser severity levels.
    if (level <= 2) return ThrottlingSeverity::LIGHT;
    if (level <= 4) return ThrottlingSeverity::MODERATE;
    return ThrottlingSeverity::SEVERE;
}

}  // namespace

ApThermalPolicy::~ApThermalPolicy() {
    for (size_t i = 0; i < cpuRequests_.size(); ++i) {
        if (cpuRequests_[i].get() >= 0 &&
            !writeValue(cpuRequests_[i].get(), std::to_string(cpuMax_[i]))) {
            LOG(ERROR) << "Cannot release the AP thermal CPU request";
        }
    }
    if (hasDisplayPolicy() && !setDisplayLimit(0)) {
        LOG(ERROR) << "Cannot release the AP thermal display request";
    }
    if (hasChargingPolicy() && !setChargingLimit(0)) {
        LOG(ERROR) << "Cannot release the AP thermal charging request";
    }
    if (gpuRequest_.get() >= 0 && !setGpuLimit(0)) {
        LOG(ERROR) << "Cannot release the AP thermal GPU request";
    }
}

bool ApThermalPolicy::initialize() {
    // All universal7870 devices share the Exynos 7870 board thermal profile.
    const auto model = ::android::base::GetProperty("ro.boot.vendor.universal7870.device", "");
    firstTrip_ = 420;
    skinOffset_ = 80;
    displayFirstTrip_ = 460;

    // Use the AP thermistor, never a die-temperature fallback for the skin estimate.
    for (const auto* candidate : {"/sys/devices/virtual/sec/sec-ap-thermistor/temperature",
                                  "/sys/class/sec/sec-ap-thermistor/temperature"}) {
        int value;
        if (readTemperature(candidate, &value)) {
            path_ = candidate;
            break;
        }
    }
    if (path_.empty()) {
        LOG(ERROR) << "Cannot read the AP thermistor";
        return false;
    }

    // The 7870 cpufreq driver exposes one policy per CPU cluster at cpu0 and cpu4.
    for (size_t i = 0; i < cpuRequests_.size(); ++i) {
        const auto maxPath = "/sys/devices/system/cpu/cpu" + std::to_string(i * 4) +
                "/cpufreq/cpuinfo_max_freq";
        const auto limitPath = "/sys/devices/system/cpu/cpu" + std::to_string(i * 4) +
                "/cpufreq/scaling_max_freq";
        if (!readValue(maxPath, &cpuMax_[i]) && !readValue(limitPath, &cpuMax_[i])) {
            LOG(ERROR) << "Cannot read the maximum frequency of CPU cluster " << i;
            return false;
        }
        cpuRequests_[i].reset(TEMP_FAILURE_RETRY(open(limitPath.c_str(), O_WRONLY | O_CLOEXEC)));
        if (cpuRequests_[i].get() < 0) {
            PLOG(ERROR) << "Cannot open " << limitPath;
            return false;
        }
    }

    gpuRequest_.reset(TEMP_FAILURE_RETRY(open(
            "/sys/devices/11400000.mali/thermal_max_lock", O_WRONLY | O_CLOEXEC)));
    if (gpuRequest_.get() < 0) {
        if (errno != ENOENT) {
            PLOG(ERROR) << "Cannot open the AP thermal GPU request";
            return false;
        }
        // Allow the CPU policy to run on kernels without a separate GPU cap.
        LOG(WARNING) << "No independent AP thermal GPU request; keeping kernel GPU protection";
    }

    chargingRequest_.reset(TEMP_FAILURE_RETRY(open(
            "/sys/class/power_supply/battery/siop_level", O_WRONLY | O_CLOEXEC)));
    if (!hasChargingPolicy()) {
        if (errno != ENOENT) {
            PLOG(ERROR) << "Cannot open the AP thermal charging request";
            return false;
        }
        LOG(WARNING) << "No independent AP charging request; keeping kernel charging protection";
    }

    displayRequest_.reset(TEMP_FAILURE_RETRY(open(
            "/sys/class/lcd/panel/thermal_max_brightness", O_WRONLY | O_CLOEXEC)));
    if (!hasDisplayPolicy()) {
        if (errno != ENOENT) {
            PLOG(ERROR) << "Cannot open the AP thermal display request";
            return false;
        }
        LOG(WARNING) << "No independent AP display request; keeping normal brightness control";
    }

    threshold_.type = TemperatureType::SKIN;
    threshold_.name = "ap-skin-estimate";
    threshold_.hotThrottlingThresholds.assign(kSeverityCount, NAN);
    threshold_.coldThrottlingThresholds.assign(kSeverityCount, NAN);
    for (const auto severity : {ThrottlingSeverity::LIGHT, ThrottlingSeverity::MODERATE,
                                ThrottlingSeverity::SEVERE}) {
        const auto index = static_cast<size_t>(severity);
        int trip = firstTrip_ + 2 * (static_cast<int>(index) - 1) * kTripStep;
        if (hasGpuPolicy()) trip = std::min(trip, firstTrip_ + static_cast<int>(index) * kTripStep);
        threshold_.hotThrottlingThresholds[index] = (trip - skinOffset_) / 10.0f;
    }
    temperature_.type = TemperatureType::SKIN;
    temperature_.name = threshold_.name;
    coolingDevice_.type = CoolingType::CPU;
    coolingDevice_.name = "ap-cpu-limit";
    gpuCoolingDevice_.type = CoolingType::GPU;
    gpuCoolingDevice_.name = "ap-gpu-limit";
    chargingCoolingDevice_.type = CoolingType::BATTERY;
    chargingCoolingDevice_.name = "ap-charging-limit";
    displayCoolingDevice_.type = CoolingType::DISPLAY;
    displayCoolingDevice_.name = "ap-display-limit";
    enabled_ = true;
    if (model.empty()) {
        LOG(INFO) << "Using the Exynos 7870 AP thermal profile at " << path_;
    } else {
        LOG(INFO) << "Using the Exynos 7870 AP thermal profile for " << model << " at " << path_;
    }
    return update();
}

bool ApThermalPolicy::setCpuLimit(size_t level) {
    if (appliedLevel_ == static_cast<int>(level)) return true;
    for (size_t i = 0; i < cpuRequests_.size(); ++i) {
        int limit = kCpuLimits[level];
        if (limit < 0 || limit > cpuMax_[i]) limit = cpuMax_[i];
        if (!writeValue(cpuRequests_[i].get(), std::to_string(limit))) {
            PLOG(ERROR) << "Cannot update the AP thermal CPU request";
            return false;
        }
    }
    appliedLevel_ = static_cast<int>(level);
    const int logLimit = kCpuLimits[level] < 0 ? cpuMax_[0] : kCpuLimits[level];
    LOG(INFO) << "AP thermal CPU limit: " << logLimit << " kHz, level " << level;
    return true;
}

bool ApThermalPolicy::setGpuLimit(size_t level) {
    if (!hasGpuPolicy() || appliedGpuLevel_ == static_cast<int>(level)) return true;
    const auto value = std::to_string(kGpuLimits[level]);
    if (!writeValue(gpuRequest_.get(), value)) {
        PLOG(ERROR) << "Cannot update the AP thermal GPU request";
        return false;
    }
    appliedGpuLevel_ = static_cast<int>(level);
    LOG(INFO) << "AP thermal GPU limit: " << value << " MHz, level " << level;
    return true;
}

bool ApThermalPolicy::setChargingLimit(size_t level) {
    if (!hasChargingPolicy() || appliedChargingLevel_ == static_cast<int>(level)) return true;
    const auto value = std::to_string(policy::kChargingLevels[level]);
    if (!writeValue(chargingRequest_.get(), value)) {
        PLOG(ERROR) << "Cannot update the AP thermal charging request";
        return false;
    }
    appliedChargingLevel_ = static_cast<int>(level);
    LOG(INFO) << "AP thermal charging limit: " << value << "%, level " << level;
    return true;
}

bool ApThermalPolicy::setDisplayLimit(size_t level) {
    if (!hasDisplayPolicy() || appliedDisplayLevel_ == static_cast<int>(level)) return true;
    const auto value = std::to_string(kDisplayLimits[level]);
    if (!writeValue(displayRequest_.get(), value)) {
        PLOG(ERROR) << "Cannot update the AP thermal display request";
        return false;
    }
    appliedDisplayLevel_ = static_cast<int>(level);
    LOG(INFO) << "AP thermal brightness limit: " << value << ", level " << level;
    return true;
}

bool ApThermalPolicy::updateChargingLimit(int ap) {
    if (!hasChargingPolicy()) return true;
    int battery;
    if (!readTemperature("/sys/class/power_supply/battery/temp", &battery)) return false;
    // A missing producer keeps the conservative screen-on charging policy.
    const bool screenOn = ::android::base::GetBoolProperty(
            "vendor.universal7870.interactive", true);
    const auto level = policy::nextChargingLevel(ap, battery, screenOn, chargingLevel_);
    if (!setChargingLimit(level)) return false;
    chargingLevel_ = level;
    return true;
}

void ApThermalPolicy::setUnavailable() {
    std::lock_guard lock(mutex_);
    available_ = false;
}

bool ApThermalPolicy::update() {
    if (!enabled_) return true;
    int raw;
    const int64_t now = bootTimeMs();
    if (now < 0 || !readTemperature(path_, &raw)) {
        // Preserve the last cap; a failed read must not release thermal mitigation.
        samples_.clear();
        setUnavailable();
        return false;
    }
    // CLOCK_BOOTTIME includes suspend. Do not average old, pre-suspend samples
    // into the first reading after a long sleep or delayed scheduling.
    if (lastSampleMs_ && now - lastSampleMs_ > kResetAfterMs) samples_.clear();
    lastSampleMs_ = now;
    samples_.push_back(raw);
    if (samples_.size() > kWindowSize) samples_.pop_front();
    const int filtered = std::accumulate(samples_.begin(), samples_.end(), 0) /
            static_cast<int>(samples_.size());

    const size_t level = policy::nextLevel(filtered, firstTrip_, level_, kCpuLimits.size());
    const size_t gpuLevel = hasGpuPolicy()
            ? policy::nextLevel(filtered, firstTrip_ + kTripStep, gpuLevel_, kGpuLimits.size()) : 0;
    const size_t displayLevel = hasDisplayPolicy()
            ? policy::nextLevel(filtered, displayFirstTrip_, displayLevel_, kDisplayLimits.size()) : 0;
    if (!setCpuLimit(level) || !setGpuLimit(gpuLevel) || !updateChargingLimit(filtered) ||
        !setDisplayLimit(displayLevel)) {
        setUnavailable();
        return false;
    }
    level_ = level;
    gpuLevel_ = gpuLevel;
    displayLevel_ = displayLevel;
    std::lock_guard lock(mutex_);
    // Samsung estimates skin temperature as filtered AP temperature minus model gap.
    temperature_.value = (filtered - skinOffset_) / 10.0f;
    temperature_.throttlingStatus = std::max(severityForLevel(level_),
            static_cast<ThrottlingSeverity>(gpuLevel_));
    coolingDevice_.value = level_;
    gpuCoolingDevice_.value = gpuLevel_;
    chargingCoolingDevice_.value = chargingLevel_;
    displayCoolingDevice_.value = displayLevel_;
    available_ = true;
    return true;
}

bool ApThermalPolicy::getTemperature(Temperature* out) const {
    std::lock_guard lock(mutex_);
    if (!available_) return false;
    *out = temperature_;
    return true;
}

CoolingDevice ApThermalPolicy::getCoolingDevice() const {
    std::lock_guard lock(mutex_);
    return coolingDevice_;
}

CoolingDevice ApThermalPolicy::getGpuCoolingDevice() const {
    std::lock_guard lock(mutex_);
    return gpuCoolingDevice_;
}

CoolingDevice ApThermalPolicy::getChargingCoolingDevice() const {
    std::lock_guard lock(mutex_);
    return chargingCoolingDevice_;
}

CoolingDevice ApThermalPolicy::getDisplayCoolingDevice() const {
    std::lock_guard lock(mutex_);
    return displayCoolingDevice_;
}

}  // namespace aidl::android::hardware::thermal
