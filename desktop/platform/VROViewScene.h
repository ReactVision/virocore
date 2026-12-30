//
//  VROViewScene.h
//
//  The part of the macOS view that VROPlatformUtil.cpp names. The hosts here own their render
//  loop and queue renderer tasks through VROPlatformSetUseDirectRendererQueue(), so no view
//  exists; ios/ViroKit/VROViewScene.h is a UIKit view and does not compile on macOS.
//

#ifndef VROViewScene_h
#define VROViewScene_h

#import <AppKit/AppKit.h>
#include <functional>

@interface VROViewScene : NSView
- (void)queueRendererTask:(std::function<void()>)task;
@end

#endif /* VROViewScene_h */
