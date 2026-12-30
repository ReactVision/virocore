//
//  VRORiveRuntimeConfig.h
//  ViroKit
//
//  The defines and renames the Rive archives are built with
//  (scripts/build-rive-runtime-apple.sh, apple/rive/premake5.lua). Rive's
//  headers change class layout on some of them, so every source that includes a
//  rive header includes this first, whatever the Xcode configuration. Such
//  sources also need the compiler flags listed in docs/RIVE_APPLE.md.
//

#ifndef VRORiveRuntimeConfig_h
#define VRORiveRuntimeConfig_h

#if !__has_feature(objc_arc)
#error "Rive sources need -fobjc-arc: rive's Metal classes hold ARC-managed members in their headers"
#endif
#if __has_feature(cxx_rtti) || __has_feature(cxx_exceptions)
#error "Rive sources need -fno-rtti -fno-exceptions, like the archives"
#endif

// The archives are release builds.
#undef DEBUG
#ifndef NDEBUG
#define NDEBUG 1
#endif
#define RELEASE 1

#define WITH_RIVE_TEXT 1
#define WITH_RIVE_LAYOUT 1
#define YOGA_EXPORT

#include <TargetConditionals.h>
#if TARGET_OS_VISION
  #if TARGET_OS_SIMULATOR
    #define RIVE_XROS_SIMULATOR 1
  #else
    #define RIVE_XROS 1
  #endif
#elif TARGET_OS_IOS
  #if TARGET_OS_SIMULATOR
    #define RIVE_IOS_SIMULATOR 1
  #else
    #define RIVE_IOS 1
  #endif
#else
  #define RIVE_MACOSX 1
#endif

#include "rive_yoga_renames.h"
#include "rive_harfbuzz_renames.h"

#endif /* VRORiveRuntimeConfig_h */
