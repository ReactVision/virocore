//
//  VRORiveSharedSources.mm
//  ViroKit
//
//  Compiles the GPU-neutral Rive sources that Android and Apple share, with the
//  flags the Rive archives use (docs/RIVE_APPLE.md).
//

#if VIRO_WITH_RIVE

#include "VRORiveRuntimeConfig.h"

#include "../../../android/sharedCode/src/main/cpp/VRORivePanelGeometry.cpp"
#include "../../../android/sharedCode/src/main/cpp/VRORivePanelContent.cpp"
#include "../../../android/sharedCode/src/main/cpp/VRORivePanelPlayer.cpp"

#endif // VIRO_WITH_RIVE
