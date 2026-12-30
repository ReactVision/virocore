//
//  VROSoundEngineApple.h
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

#ifndef VROSoundEngineApple_h
#define VROSoundEngineApple_h

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "VROSound.h"
#include "VROSoundData.h"

class VRORenderContext;
class VROSoundGraph;
struct VROSoundSource;

/*
 The audio engine behind the sounds of the Metal driver on visionOS and macOS: an
 AVAudioEngine whose AVAudioEnvironmentNode places Spatial sources and ambisonic
 SoundFields around the listener, and whose main mixer takes Normal (head-locked)
 stereo sources.

 Any thread may call the methods below. They return at once: the work is done in order
 on a serial queue that owns the AVAudioEngine. The AVAudioEngine is created and started
 when the first sound plays.
 */
class VROSoundEngineApple {

public:

    static std::shared_ptr<VROSoundEngineApple> create();
    virtual ~VROSoundEngineApple();

    /*
     Take the listener's pose from the frame's camera. Sounds are given world positions
     (VRONode::computeTransforms), so this is the only place the camera is applied.
     Render thread only.
     */
    void updateListener(const VRORenderContext &context);

    /*
     Stop and restart all output when the renderer is paused and resumed.
     */
    void pause();
    void resume();

    /*
     Reverberation for Spatial sources. AVFoundation has no room model, only factory
     reverb presets and a wet/dry blend per source, so the room is reduced to its
     reverberation time, which picks the preset, and to its average reflectance, which
     sets the blend. Early reflections, the room's proportions and the different
     absorption of each surface are lost. A size of zero turns the reverb off.
     */
    void setRoom(float sizeX, float sizeY, float sizeZ, const std::string &wallMaterial,
                 const std::string &ceilingMaterial, const std::string &floorMaterial);

    /*
     See VRODriver::playSoundOneShot. The clip stays decoded in the engine, and up to
     kMaxOneShotVoices plays of it sound at once; one more ends the oldest. Returns false
     if the data has not loaded yet, or for a SoundField.
     */
    bool playOneShot(std::shared_ptr<VROSoundData> data, VROSoundType type,
                     VROVector3f position, float volume, VROSoundRolloffModel rolloffModel,
                     float minDistance, float maxDistance);
    static const int kMaxOneShotVoices = 8;

#pragma mark - Sources, used by VROSoundApple

    /*
     onFinish and onError are invoked on the engine's queue: when the source has played
     to its end, and when it was asked to play and the engine could not.
     */
    std::shared_ptr<VROSoundSource> newSource(VROSoundType type,
                                              std::function<void()> onFinish,
                                              std::function<void(std::string error)> onError);

    /*
     Decode the file (a path or a file:// URL) for the source. onLoaded is invoked on the
     engine's queue, with an empty string on success. A source asked to play before that
     starts then.
     */
    void load(std::shared_ptr<VROSoundSource> source, std::string file,
              std::function<void(std::string error)> onLoaded);
    void release(std::shared_ptr<VROSoundSource> source);

    void play(std::shared_ptr<VROSoundSource> source);
    void pause(std::shared_ptr<VROSoundSource> source);
    void seek(std::shared_ptr<VROSoundSource> source, float seconds);
    void setLoop(std::shared_ptr<VROSoundSource> source, bool loop);
    void setVolume(std::shared_ptr<VROSoundSource> source, float volume, bool muted);
    void setPosition(std::shared_ptr<VROSoundSource> source, VROVector3f position);
    void setRotation(std::shared_ptr<VROSoundSource> source, VROQuaternion rotation);
    void setRolloff(std::shared_ptr<VROSoundSource> source, VROSoundRolloffModel model,
                    float minDistance, float maxDistance);

#pragma mark - Offline rendering, for tests

    /*
     Render on request instead of to an audio device, which then need not exist. Must be
     called before anything has played. Returns false if the engine refuses.
     */
    bool enableManualRendering(double sampleRate, uint32_t maximumFrameCount);

    /*
     Wait for everything asked of the engine so far, decoding included.
     */
    void waitUntilIdle();

    /*
     Append the next frames of the engine's stereo output to left and right.
     */
    bool renderManually(size_t frameCount, std::vector<float> *left, std::vector<float> *right);

private:

    VROSoundEngineApple();

    const std::shared_ptr<VROSoundGraph> _graph;

    // The pose last sent to the graph. Render thread only.
    VROVector3f _listenerPosition;
    VROVector3f _listenerForward;
    VROVector3f _listenerUp;
};

#endif /* VROSoundEngineApple_h */
