//
//  VROSoundEngineApple.mm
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

#include "VROSoundEngineApple.h"
#include <algorithm>
#include "VROCamera.h"
#include "VROLog.h"
#include "VRORenderContext.h"
#include "VROSoundGraphApple.h"
#include "VROSoundRoom.h"

std::shared_ptr<VROSoundEngineApple> VROSoundEngineApple::create() {
    return std::shared_ptr<VROSoundEngineApple>(new VROSoundEngineApple());
}

VROSoundEngineApple::VROSoundEngineApple() :
    _graph(std::make_shared<VROSoundGraph>()),
    _listenerForward(0, 0, -1),
    _listenerUp(0, 1, 0) {
}

VROSoundEngineApple::~VROSoundEngineApple() {
    _graph->async([](VROSoundGraph &graph) {
        graph.shutdown();
    });
}

static bool VROIsSameVector(const VROVector3f &a, const VROVector3f &b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

void VROSoundEngineApple::updateListener(const VRORenderContext &context) {
    const VROCamera &camera = context.getCamera();
    const VROVector3f position = camera.getPosition();
    const VROVector3f forward = camera.getForward();
    const VROVector3f up = camera.getUp();
    if (VROIsSameVector(position, _listenerPosition) && VROIsSameVector(forward, _listenerForward) &&
        VROIsSameVector(up, _listenerUp)) {
        return;
    }
    // A camera that has no pose yet, or a tracking loss reported as NaN.
    if (!(forward.magnitude() > 0.5f) || !(up.magnitude() > 0.5f) || !(position.magnitude() < 1e9f)) {
        return;
    }
    _listenerPosition = position;
    _listenerForward = forward;
    _listenerUp = up;
    _graph->async([position, forward, up](VROSoundGraph &graph) {
        graph.setListener(position, forward, up);
    });
}

void VROSoundEngineApple::pause() {
    _graph->async([](VROSoundGraph &graph) {
        graph.setSuspended(true);
    });
}

void VROSoundEngineApple::resume() {
    _graph->async([](VROSoundGraph &graph) {
        graph.setSuspended(false);
    });
}

void VROSoundEngineApple::setRoom(float sizeX, float sizeY, float sizeZ, const std::string &wallMaterial,
                                  const std::string &ceilingMaterial, const std::string &floorMaterial) {
    const VROSoundRoom room = VROSoundRoom::estimate(sizeX, sizeY, sizeZ, wallMaterial,
                                                     ceilingMaterial, floorMaterial);
    _graph->async([room](VROSoundGraph &graph) {
        graph.setRoom(room);
    });
}

bool VROSoundEngineApple::playOneShot(std::shared_ptr<VROSoundData> data, VROSoundType type,
                                      VROVector3f position, float volume, VROSoundRolloffModel rolloffModel,
                                      float minDistance, float maxDistance) {
    if (!data || type == VROSoundType::SoundField) {
        return false;
    }
    const std::string file = data->getLocalFilePath();
    if (file.empty()) {
        pwarn("One-shot sound skipped: its data is not loaded yet");
        return false;
    }
    std::shared_ptr<VROSoundSource> source = newSource(type, nullptr, nullptr);
    source->position = position;
    source->volume = volume;
    source->rolloffModel = rolloffModel;
    source->minDistance = minDistance;
    source->maxDistance = maxDistance;
    // Holds the data, which deletes a downloaded file when it is destroyed.
    _graph->decode(file, true, [data, file, source](VROSoundGraph &graph, std::shared_ptr<const VROSoundClip> clip,
                                                    std::string error) {
        graph.setClip(source, clip, &error);
        if (!error.empty()) {
            pwarn("One-shot sound skipped: %s", error.c_str());
            return;
        }
        graph.playOneShot(file, source);
    });
    return true;
}

std::shared_ptr<VROSoundSource> VROSoundEngineApple::newSource(VROSoundType type, std::function<void()> onFinish,
                                                               std::function<void(std::string error)> onError) {
    std::shared_ptr<VROSoundSource> source = std::make_shared<VROSoundSource>();
    source->type = type;
    source->onFinish = onFinish;
    source->onError = onError;
    return source;
}

void VROSoundEngineApple::load(std::shared_ptr<VROSoundSource> source, std::string file,
                               std::function<void(std::string error)> onLoaded) {
    _graph->decode(file, false, [source, onLoaded](VROSoundGraph &graph, std::shared_ptr<const VROSoundClip> clip,
                                                   std::string error) {
        graph.setClip(source, clip, &error);
        onLoaded(error);
    });
}

void VROSoundEngineApple::release(std::shared_ptr<VROSoundSource> source) {
    _graph->async([source](VROSoundGraph &graph) {
        graph.remove(source);
    });
}

void VROSoundEngineApple::play(std::shared_ptr<VROSoundSource> source) {
    _graph->async([source](VROSoundGraph &graph) {
        graph.play(source);
    });
}

void VROSoundEngineApple::pause(std::shared_ptr<VROSoundSource> source) {
    _graph->async([source](VROSoundGraph &graph) {
        graph.pause(source);
    });
}

void VROSoundEngineApple::seek(std::shared_ptr<VROSoundSource> source, float seconds) {
    _graph->async([source, seconds](VROSoundGraph &graph) {
        source->seekSeconds = seconds > 0 ? seconds : 0;
        graph.applySeek(*source);
    });
}

void VROSoundEngineApple::setLoop(std::shared_ptr<VROSoundSource> source, bool loop) {
    _graph->async([source, loop](VROSoundGraph &graph) {
        source->loop = loop;
        if (source->voice) {
            source->voice->setLoop(loop);
            // As on iOS: looping a sound that ran out, and was not paused, starts it again.
            if (loop && source->playing) {
                graph.play(source);
            }
        }
    });
}

void VROSoundEngineApple::setVolume(std::shared_ptr<VROSoundSource> source, float volume, bool muted) {
    _graph->async([source, volume, muted](VROSoundGraph &graph) {
        source->volume = volume;
        source->muted = muted;
        graph.applyGainAndPosition(*source);
    });
}

void VROSoundEngineApple::setPosition(std::shared_ptr<VROSoundSource> source, VROVector3f position) {
    _graph->async([source, position](VROSoundGraph &graph) {
        source->position = position;
        graph.applyGainAndPosition(*source);
    });
}

void VROSoundEngineApple::setRotation(std::shared_ptr<VROSoundSource> source, VROQuaternion rotation) {
    _graph->async([source, rotation](VROSoundGraph &graph) {
        source->rotation = rotation;
        if (source->voice) {
            source->voice->setRotation(rotation);
        }
    });
}

void VROSoundEngineApple::setRolloff(std::shared_ptr<VROSoundSource> source, VROSoundRolloffModel model,
                                     float minDistance, float maxDistance) {
    _graph->async([source, model, minDistance, maxDistance](VROSoundGraph &graph) {
        source->rolloffModel = model;
        source->minDistance = minDistance;
        source->maxDistance = maxDistance;
        graph.applyGainAndPosition(*source);
    });
}

bool VROSoundEngineApple::enableManualRendering(double sampleRate, uint32_t maximumFrameCount) {
    bool enabled = false;
    _graph->sync([&](VROSoundGraph &graph) {
        enabled = graph.enableManualRendering(sampleRate, maximumFrameCount);
    });
    return enabled;
}

void VROSoundEngineApple::waitUntilIdle() {
    _graph->waitUntilIdle();
}

bool VROSoundEngineApple::renderManually(size_t frameCount, std::vector<float> *left, std::vector<float> *right) {
    bool rendered = false;
    _graph->sync([&](VROSoundGraph &graph) {
        rendered = graph.renderManually(frameCount, left, right);
    });
    return rendered;
}
