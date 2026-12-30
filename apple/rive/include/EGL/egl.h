// Stand-in for <EGL/egl.h> on Apple platforms. The Rive sources shared with
// Android include VRORivePanel.h for its fit and option types; that header also
// names these two handles in a texture-ring method that is not built here.
// Only the sources in ios/ViroKit/Rive have this directory on their path.
#pragma once
typedef void *EGLDisplay;
typedef void *EGLContext;
