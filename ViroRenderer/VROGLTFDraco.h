//
//  VROGLTFDraco.h
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

#ifndef VROGLTFDraco_h
#define VROGLTFDraco_h

#include <string>

namespace tinygltf {
    class Model;
}

/**
 * Decodes every primitive compressed with KHR_draco_mesh_compression into ordinary buffers, bufferViews
 * and accessors added to the model, and points the primitive at those, so that nothing after this needs
 * to know about Draco. A primitive that also has uncompressed data keeps using it, unless the file
 * requires the extension.
 *
 * Returns false, with the reason in outError, if a primitive cannot be decoded. The model is then
 * incomplete and must not be used.
 */
bool decodeDracoMeshes(tinygltf::Model &model, std::string &outError);

#endif /* VROGLTFDraco_h */
