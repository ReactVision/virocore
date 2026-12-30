//
//  VROSoundApple.h
//  ViroKit
//
//  Copyright © 2026 ReactVision. All rights reserved.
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

#ifndef VROSoundApple_h
#define VROSoundApple_h

#include <functional>
#include <memory>
#include <string>
#include "VROSound.h"
#include "VROSoundData.h"
#include "VROSoundDataDelegate.h"

class VROSoundEngineApple;
struct VROSoundSource;

/*
 A sound of the Metal driver on visionOS and macOS, played by VROSoundEngineApple.

 The delegate is always called on the rendering thread (VROPlatformDispatchAsyncRenderer),
 which on visionOS, as on iOS, is the main thread.
 */
class VROSoundApple : public VROSound, public VROSoundDataDelegate,
                      public std::enable_shared_from_this<VROSoundApple> {

public:

    static std::shared_ptr<VROSoundApple> create(std::string resource, VROResourceType resourceType,
                                                 std::shared_ptr<VROSoundEngineApple> engine,
                                                 VROSoundType type);
    static std::shared_ptr<VROSoundApple> create(std::shared_ptr<VROSoundData> data,
                                                 std::shared_ptr<VROSoundEngineApple> engine,
                                                 VROSoundType type);

    // Use create().
    VROSoundApple(std::shared_ptr<VROSoundData> data, std::shared_ptr<VROSoundEngineApple> engine,
                  VROSoundType type);
    virtual ~VROSoundApple();

    /*
     A sound played before it is ready starts once it is.
     */
    void play() override;
    void pause() override;
    void setVolume(float volume) override;
    void setMuted(bool muted) override;
    void setLoop(bool loop) override;
    void seekToTime(float seconds) override;
    void setDelegate(std::shared_ptr<VROSoundDelegateInternal> delegate) override;

    // Used by SoundField
    void setRotation(VROQuaternion rotation) override;

    // Used by SpatialSound
    void setPosition(VROVector3f position) override;
    VROVector3f getPosition() override;
    void setTransformedPosition(VROVector3f transformedPosition) override;
    void setDistanceRolloffModel(VROSoundRolloffModel model, float minDistance,
                                 float maxDistance) override;

#pragma mark VROSoundDataDelegate Implementation

    void dataIsReady() override;
    void dataError(std::string error) override;

private:

    enum class Status { Loading, Ready, Failed };

    const std::shared_ptr<VROSoundData> _data;
    const std::weak_ptr<VROSoundEngineApple> _engine;
    std::shared_ptr<VROSoundSource> _source;

    // Rendering thread only.
    Status _status = Status::Loading;
    std::string _error;
    std::weak_ptr<VROSoundDelegateInternal> _notifiedDelegate;

    void setup();
    void dispatchStatus(Status status, std::string error);
    void notifyStatus();
};

#endif /* VROSoundApple_h */
