/* Force-included by android_ndk_arm64.toolchain.cmake.
 *
 * NDK r27 libc++ headers expect a libc++_shared.so that exports the stringstream
 * instantiations and __libcpp_verbose_abort. The Android 11 rootfs one is older and
 * has neither, so tell the headers to emit / avoid them instead. */
#pragma once
#ifdef __cplusplus
#include <__availability>
#undef _LIBCPP_AVAILABILITY_HAS_ADDITIONAL_IOSTREAM_EXPLICIT_INSTANTIATIONS_1
#define _LIBCPP_AVAILABILITY_HAS_ADDITIONAL_IOSTREAM_EXPLICIT_INSTANTIATIONS_1 0
#undef _LIBCPP_AVAILABILITY_HAS_VERBOSE_ABORT
#define _LIBCPP_AVAILABILITY_HAS_VERBOSE_ABORT 0
#endif
