//
//  VROSoundVoice.h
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

#ifndef VROSoundVoice_h
#define VROSoundVoice_h

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include "VROSound.h"

/*
 A decoded sound file: float samples, one vector per channel, all the same length.
 */
struct VROSoundClip {
    std::vector<std::vector<float>> channels;

    size_t frameCount() const {
        return channels.empty() ? 0 : channels[0].size();
    }
};

/*
 The gain, in [0, 1], of a source at the given distance in metres. These are the
 curves of the Google audio engine behind the iOS and Android drivers (as published
 in Resonance Audio's distance_attenuation.cc), so a scene falls off alike everywhere:
 full gain up to max(minDistance, 1 m), silence beyond maxDistance, and in between a
 straight line (Linear) or 1 / (1 + d) scaled to reach zero at maxDistance (Logarithmic).
 None is always 1.
 */
float VROSoundRolloffGain(VROSoundRolloffModel model, float distance,
                          float minDistance, float maxDistance);

/*
 Plays one clip into the buffers an audio callback hands it. The control methods are
 called from one thread at a time (the sound engine's queue) and render() from the
 audio thread; they share only atomics, and render() does not lock or allocate.

 The number of output channels depends on the type: Normal renders 2 (a mono clip goes
 to both), Spatial 1 (the average of the clip's channels) and SoundField 4 (ACN order,
 turned by setRotation).
 */
class VROSoundVoice {

public:

    /*
     onEnd is invoked on the audio thread each time the clip runs out, so it must not
     block or allocate.
     */
    VROSoundVoice(std::shared_ptr<const VROSoundClip> clip, VROSoundType type,
                  std::function<void()> onEnd);

    static int getOutputChannelCount(VROSoundType type);

    /*
     True if a clip with this many channels can play as the given type.
     */
    static bool supportsChannelCount(VROSoundType type, size_t channelCount);

    /*
     Play from the current position, or from the start if the clip had run out.
     */
    void start();
    void pause();
    void seekToFrame(size_t frame);
    void setLoop(bool loop);
    void setGain(float gain);
    void setRotation(VROQuaternion rotation);

    /*
     True once for each time the clip has run out. Leaves the voice paused, unless it
     was started again in the meantime.
     */
    bool consumeEnd();

    /*
     True if the voice is paused, has run out or was never started.
     */
    bool isStopped() const {
        return !_playing.load();
    }

    /*
     Fill the output channels with the next frames. Returns false if they are silent
     because the voice is not playing. Gain changes, pauses and resumes are ramped over
     one call so they do not click.
     */
    bool render(float *const *output, size_t frameCount);

private:

    const std::shared_ptr<const VROSoundClip> _clip;
    const VROSoundType _type;
    const std::function<void()> _onEnd;

    // Written by the control thread, read by the audio thread.
    std::atomic<bool> _playing { false };
    std::atomic<bool> _loop { false };
    std::atomic<float> _gain { 1.0f };
    std::atomic<uint32_t> _starts { 0 };
    std::atomic<int64_t> _seekFrame { -1 };
    // A read during setRotation can mix two rotations. It is normalized and lasts one
    // buffer.
    std::atomic<float> _rotationX { 0.0f };
    std::atomic<float> _rotationY { 0.0f };
    std::atomic<float> _rotationZ { 0.0f };
    std::atomic<float> _rotationW { 1.0f };

    // Written by the audio thread, read by the control thread.
    std::atomic<uint32_t> _ends { 0 };
    std::atomic<uint32_t> _endedStart { 0 };

    // Control thread only.
    uint32_t _consumedEnds = 0;

    // Audio thread only.
    size_t _cursor = 0;
    float _level = 0;
    bool _ended = false;
    uint32_t _renderedStart = 0;
    float _matrix[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };

    void mix(float *const *output, size_t offset, size_t frameCount,
             float level, float levelStep);
    void updateRotationMatrix();
};

#endif /* VROSoundVoice_h */
