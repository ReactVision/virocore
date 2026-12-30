//
//  VROVertexBufferMetal.h
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
//
//  Permission is hereby granted, free of charge, to any person obtaining
//  a copy of this software and associated documentation files (the
//  "Software"), to deal in the Software without restriction, including
//  without limitation the rights to use, copy, modify, merge, publish,
//  distribute, sublicense, and/or sell copies of the Software, and to
//  permit persons to whom the Software is furnished to do so, subject to
//  the following conditions:
//
//  The above copyright notice and this permission notice shall be included
//  in all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//  CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//  TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

#ifndef VROVertexBufferMetal_h
#define VROVertexBufferMetal_h

#include "VRODefines.h"
#if VRO_METAL

#include "VROVertexBuffer.h"
#include "VROLog.h"
#include <cstdint>

/*
 Vertex buffer for the Metal driver.

 VROGeometrySubstrateMetal gathers a geometry's attributes into one interleaved MTLBuffer
 of its own, so the vertex data is uploaded by the substrate and this object holds the CPU
 copy it reads. hydrate() therefore has nothing to do. updateData() replaces the CPU copy
 and advances the version, which tells every substrate reading the buffer to gather again
 before its next draw.
 */
class VROVertexBufferMetal final : public VROVertexBuffer {
public:

    VROVertexBufferMetal(std::shared_ptr<VROData> data, VROVertexBufferUsage usage) :
        VROVertexBuffer(data, usage) {}

    void hydrate() override {}

    void updateData(std::shared_ptr<VROData> newData) override {
        if (_usage == VROVertexBufferUsage::Static) {
            pwarn("VROVertexBufferMetal::updateData called on a Static buffer; ignoring. "
                  "Construct with VROVertexBufferUsage::Dynamic or Stream to enable updates.");
            return;
        }
        if (!newData) {
            pwarn("VROVertexBufferMetal::updateData called with null data; ignoring");
            return;
        }
        _data = newData;
        ++_version;
    }

    uint64_t getVersion() const { return _version; }

private:

    uint64_t _version = 0;

};

#endif  // VRO_METAL
#endif  /* VROVertexBufferMetal_h */
