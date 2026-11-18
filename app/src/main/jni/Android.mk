LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

# Here is the name of your lib.
# When you change the lib name, change also on System.loadLibrary("") under OnCreate method on StaticActivity.java
# Both must have same name
LOCAL_MODULE    := nino

# Code optimization
# -std=c++17 is required to support AIDE app with NDK support
LOCAL_CFLAGS += -Wno-error=format-security -fvisibility=hidden -ffunction-sections -fdata-sections -w
# -Werror is deliberately not combined with -w: -w silences every warning, so
# -Werror could never fire anyway and only made the next build fragile.
# -s is a linker flag and belongs to LOCAL_LDFLAGS (the link already strips
# with --strip-all).
# The MS extensions are not needed any more: the narrowing in the config
# initialisation was the only place that needed them and it is written with an
# explicit cast now.
LOCAL_CPPFLAGS += -Wno-error=format-security -fvisibility=hidden -ffunction-sections -fdata-sections -w -std=c++17
LOCAL_LDFLAGS += -Wl,--gc-sections,--strip-all

# The Thumb-2 mode exists only for the 32 bit toolchain. The 64 bit build
# uses the aarch64 toolchain, which has no arm mode.
ifeq ($(TARGET_ARCH_ABI),armeabi-v7a)
LOCAL_ARM_MODE := arm
endif

# Here you add the cpp file

LOCAL_SRC_FILES 		:= Main.cpp \
                              Tools.cpp \
                              fake_dlfcn.cpp \
							  Il2Cpp.cpp \
							  Il2CppDirect.cpp \
                              Engine/Paint.cpp \
                              Engine/Canvas.cpp \
                              Engine/Rect.cpp \
                              Engine/Typeface.cpp \
                              Engine/Path.cpp \
                              Substrate/hde64.c \
                              Substrate/SubstrateDebug.cpp \
                              Substrate/SubstrateHook.cpp \
                              Substrate/SubstratePosixMemory.cpp \
                              Substrate/And64InlineHook.cpp
	
LOCAL_CPP_FEATURES                      := exceptions
LOCAL_LDLIBS                            := -llog -landroid -lz

include $(BUILD_SHARED_LIBRARY)



