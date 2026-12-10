LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := RiotEffects
LOCAL_SRC_FILES := main.cpp mod/logger.cpp mod/config.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_CPPFLAGS := -std=c++17 -O2 -DNDEBUG -DAML32 -fno-exceptions -fno-rtti
LOCAL_CFLAGS += -mfloat-abi=softfp
LOCAL_LDLIBS := -llog
include $(BUILD_SHARED_LIBRARY)
