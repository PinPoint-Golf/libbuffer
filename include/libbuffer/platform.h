// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#if defined(__linux__) && !defined(__ANDROID__)
  #define LIBBUFFER_PLATFORM_LINUX   1
#elif defined(__ANDROID__)
  #define LIBBUFFER_PLATFORM_ANDROID 1
#elif defined(_WIN32)
  #define LIBBUFFER_PLATFORM_WINDOWS 1
#elif defined(__APPLE__)
  #include <TargetConditionals.h>
  #if TARGET_OS_IPHONE
    #define LIBBUFFER_PLATFORM_IOS   1
  #else
    #define LIBBUFFER_PLATFORM_MACOS 1
  #endif
#endif

#if defined(LIBBUFFER_PLATFORM_MACOS) || defined(LIBBUFFER_PLATFORM_IOS)
  #define LIBBUFFER_PLATFORM_APPLE   1
#endif

#if defined(_MSC_VER)
  #include <intrin.h>
  #define LIBBUFFER_CPU_PAUSE() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
  #define LIBBUFFER_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__arm__) || defined(__aarch64__)
  #define LIBBUFFER_CPU_PAUSE() __asm__ __volatile__("yield")
#else
  #define LIBBUFFER_CPU_PAUSE() ((void)0)
#endif
