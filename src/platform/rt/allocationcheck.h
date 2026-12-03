// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The RT checker (allocationcheck.cpp) replaces the C heap functions on Linux: GNUBASE_RTCHECK_MALLOC, set by
// src/platform/CMakeLists.txt where glibc's allocator names link. A sanitizer replaces them itself, so the checker
// leaves them alone in sanitizer builds, also when -fsanitize comes in through CMAKE_CXX_FLAGS instead of
// GNUBASE_SANITIZERS. Include this header before testing GNUBASE_RTCHECK_MALLOC.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_HWADDRESS__) || defined(__SANITIZE_THREAD__)
#undef GNUBASE_RTCHECK_MALLOC
#endif
#ifdef __has_feature
#if __has_feature(address_sanitizer) || __has_feature(hwaddress_sanitizer) || __has_feature(thread_sanitizer) ||       \
	__has_feature(memory_sanitizer) || __has_feature(realtime_sanitizer)
#undef GNUBASE_RTCHECK_MALLOC
#endif
#endif
