LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE := android.hardware.gatekeeper-service.universal7870
LOCAL_MODULE_STEM := android.hardware.gatekeeper-service
LOCAL_MODULE_TAGS := optional
LOCAL_MODULE_CLASS := EXECUTABLES
LOCAL_PROPRIETARY_MODULE := true
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MULTILIB := 64
LOCAL_INIT_RC := gatekeeper.rc

LOCAL_SRC_FILES := Trustlet.cpp service.cpp

LOCAL_CFLAGS := -Wall -Wextra -Werror -DLOG_ANDROID
LOCAL_CPPFLAGS := -std=c++17

LOCAL_C_INCLUDES := \
    hardware/samsung_slsi-linaro/exynos7870/mobicore/ClientLib/include \
    hardware/samsung_slsi-linaro/exynos7870/mobicore/ClientLib/include/GP \
    hardware/libhardware/include \
    system/gatekeeper/include

LOCAL_SHARED_LIBRARIES := \
    android.hardware.gatekeeper-V1-ndk \
    libbase \
    libbinder_ndk \
    liblog \
    libMcClient

include $(BUILD_EXECUTABLE)
