//
//  VRODracoTestStubs.h
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
#ifndef VRODracoTestStubs_h
#define VRODracoTestStubs_h

#include <memory>

class VRODriver;

// A driver whose vertex buffers stay on the CPU; everything else does nothing.
std::shared_ptr<VRODriver> VROTestCreateDriver();

#endif /* VRODracoTestStubs_h */
