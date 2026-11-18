# CODM 1.0.57 ships as an arm64 only split set (config.arm64_v8a), the 32 bit
# library is only used by the standalone menu app.
APP_ABI := armeabi-v7a arm64-v8a
# The game needs API 24, the menu app runs from 21. The lower one is the
# common denominator: a library built for a higher API refuses to load on an
# older device.
APP_PLATFORM := android-21
APP_STL := c++_static
APP_OPTIM := release
APP_THIN_ARCHIVE := true
APP_PIE 		:= true
