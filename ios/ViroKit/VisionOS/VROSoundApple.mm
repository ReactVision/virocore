//
//  VROSoundApple.mm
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

#include "VROSoundApple.h"
#include "VROPlatformUtil.h"
#include "VROSoundDataGVR.h"
#include "VROSoundEngineApple.h"

std::shared_ptr<VROSoundApple> VROSoundApple::create(std::string resource, VROResourceType resourceType,
                                                     std::shared_ptr<VROSoundEngineApple> engine,
                                                     VROSoundType type) {
    // Despite its name VROSoundDataGVR uses nothing of GVR: it resolves a resource to a
    // local file, downloading it if need be.
    return create(VROSoundDataGVR::create(resource, resourceType), engine, type);
}

std::shared_ptr<VROSoundApple> VROSoundApple::create(std::shared_ptr<VROSoundData> data,
                                                     std::shared_ptr<VROSoundEngineApple> engine,
                                                     VROSoundType type) {
    std::shared_ptr<VROSoundApple> sound = std::make_shared<VROSoundApple>(data, engine, type);
    sound->setup();
    return sound;
}

VROSoundApple::VROSoundApple(std::shared_ptr<VROSoundData> data, std::shared_ptr<VROSoundEngineApple> engine,
                             VROSoundType type) :
    _data(data),
    _engine(engine) {
    _type = type;
    _rolloffModel = VROSoundRolloffModel::None;
    _rolloffMinDistance = 0;
    _rolloffMaxDistance = 0;
}

VROSoundApple::~VROSoundApple() {
    std::shared_ptr<VROSoundEngineApple> engine = _engine.lock();
    if (engine && _source) {
        engine->release(_source);
    }
}

void VROSoundApple::setup() {
    std::shared_ptr<VROSoundEngineApple> engine = _engine.lock();
    if (!engine) {
        return;
    }
    std::weak_ptr<VROSoundApple> sound_w = shared_from_this();
    _source = engine->newSource(_type, [sound_w] {
        VROPlatformDispatchAsyncRenderer([sound_w] {
            std::shared_ptr<VROSoundApple> sound = sound_w.lock();
            if (sound && sound->_delegate) {
                sound->_delegate->soundDidFinish();
            }
        });
    }, [sound_w](std::string error) {
        VROPlatformDispatchAsyncRenderer([sound_w, error] {
            std::shared_ptr<VROSoundApple> sound = sound_w.lock();
            if (sound && sound->_delegate) {
                sound->_delegate->soundDidFail(error);
            }
        });
    });
    if (!_data) {
        dispatchStatus(Status::Failed, "Sound has no data");
        return;
    }
    // The data answers through dataIsReady() or dataError(), at once if it already knows
    // and from the thread its load finishes on otherwise.
    _data->setDelegate(shared_from_this());
}

#pragma mark - Loading

void VROSoundApple::dataIsReady() {
    std::shared_ptr<VROSoundEngineApple> engine = _engine.lock();
    if (!engine) {
        return;
    }
    std::weak_ptr<VROSoundApple> sound_w = shared_from_this();
    engine->load(_source, _data->getLocalFilePath(), [sound_w](std::string error) {
        std::shared_ptr<VROSoundApple> sound = sound_w.lock();
        if (sound) {
            sound->dispatchStatus(error.empty() ? Status::Ready : Status::Failed, error);
        }
    });
}

void VROSoundApple::dataError(std::string error) {
    dispatchStatus(Status::Failed, error);
}

void VROSoundApple::dispatchStatus(Status status, std::string error) {
    std::weak_ptr<VROSoundApple> sound_w = shared_from_this();
    VROPlatformDispatchAsyncRenderer([sound_w, status, error] {
        std::shared_ptr<VROSoundApple> sound = sound_w.lock();
        if (sound) {
            sound->_status = status;
            sound->_error = error;
            sound->_notifiedDelegate.reset();
            sound->notifyStatus();
        }
    });
}

void VROSoundApple::notifyStatus() {
    // Held for the call, which may replace the delegate.
    std::shared_ptr<VROSoundDelegateInternal> delegate = _delegate;
    if (!delegate || _status == Status::Loading || _notifiedDelegate.lock() == delegate) {
        return;
    }
    _notifiedDelegate = delegate;
    if (_status == Status::Ready) {
        delegate->soundIsReady();
    } else {
        delegate->soundDidFail(_error);
    }
}

void VROSoundApple::setDelegate(std::shared_ptr<VROSoundDelegateInternal> delegate) {
    _delegate = delegate;
    std::weak_ptr<VROSoundApple> sound_w = shared_from_this();
    VROPlatformDispatchAsyncRenderer([sound_w] {
        std::shared_ptr<VROSoundApple> sound = sound_w.lock();
        if (sound) {
            sound->notifyStatus();
        }
    });
}

#pragma mark - Playback

void VROSoundApple::play() {
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->play(_source);
    }
}

void VROSoundApple::pause() {
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->pause(_source);
    }
}

void VROSoundApple::setVolume(float volume) {
    _volume = volume;
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->setVolume(_source, _volume, _muted);
    }
}

void VROSoundApple::setMuted(bool muted) {
    _muted = muted;
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->setVolume(_source, _volume, _muted);
    }
}

void VROSoundApple::setLoop(bool loop) {
    _loop = loop;
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->setLoop(_source, loop);
    }
}

void VROSoundApple::seekToTime(float seconds) {
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->seek(_source, seconds);
    }
}

void VROSoundApple::setRotation(VROQuaternion rotation) {
    _rotation = rotation;
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->setRotation(_source, rotation);
    }
}

void VROSoundApple::setPosition(VROVector3f position) {
    _position = position;
}

VROVector3f VROSoundApple::getPosition() {
    return _position;
}

void VROSoundApple::setTransformedPosition(VROVector3f transformedPosition) {
    // Called for every sound on every frame.
    if (transformedPosition.x == _transformedPosition.x && transformedPosition.y == _transformedPosition.y &&
        transformedPosition.z == _transformedPosition.z) {
        return;
    }
    _transformedPosition = transformedPosition;
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->setPosition(_source, transformedPosition);
    }
}

void VROSoundApple::setDistanceRolloffModel(VROSoundRolloffModel model, float minDistance, float maxDistance) {
    _rolloffModel = model;
    _rolloffMinDistance = minDistance;
    _rolloffMaxDistance = maxDistance;
    if (std::shared_ptr<VROSoundEngineApple> engine = _engine.lock()) {
        engine->setRolloff(_source, model, minDistance, maxDistance);
    }
}
