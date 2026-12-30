//
//  VROSoundVoice.cpp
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

#include "VROSoundVoice.h"
#include <algorithm>
#include <cmath>
#include <cstring>

// Within this distance sources are not attenuated, whatever minDistance says.
static const float kNearFieldDistance = 1.0f;

float VROSoundRolloffGain(VROSoundRolloffModel model, float distance,
                          float minDistance, float maxDistance) {
    if (model == VROSoundRolloffModel::None) {
        return 1.0f;
    }
    if (distance > maxDistance) {
        return 0.0f;
    }
    minDistance = std::max(minDistance, kNearFieldDistance);
    const float interval = maxDistance - minDistance;
    if (distance <= minDistance || interval <= 1e-6f) {
        return 1.0f;
    }
    if (model == VROSoundRolloffModel::Linear) {
        return (maxDistance - distance) / interval;
    }
    const float gain = 1.0f / (1.0f + distance - minDistance);
    const float gainAtMax = 1.0f / (1.0f + interval);
    return (gain - gainAtMax) / (1.0f - gainAtMax);
}

VROSoundVoice::VROSoundVoice(std::shared_ptr<const VROSoundClip> clip, VROSoundType type,
                             std::function<void()> onEnd) :
    _clip(clip),
    _type(type),
    _onEnd(onEnd) {
}

int VROSoundVoice::getOutputChannelCount(VROSoundType type) {
    switch (type) {
        case VROSoundType::Spatial:    return 1;
        case VROSoundType::SoundField: return 4;
        default:                       return 2;
    }
}

bool VROSoundVoice::supportsChannelCount(VROSoundType type, size_t channelCount) {
    switch (type) {
        case VROSoundType::Spatial:    return channelCount >= 1;
        case VROSoundType::SoundField: return channelCount == 4;
        default:                       return channelCount == 1 || channelCount == 2;
    }
}

#pragma mark - Control

void VROSoundVoice::start() {
    _starts.fetch_add(1);
    _playing.store(true);
}

void VROSoundVoice::pause() {
    _playing.store(false);
}

void VROSoundVoice::seekToFrame(size_t frame) {
    _seekFrame.store((int64_t) std::min(frame, _clip->frameCount()));
}

void VROSoundVoice::setLoop(bool loop) {
    _loop.store(loop);
}

void VROSoundVoice::setGain(float gain) {
    _gain.store(gain);
}

void VROSoundVoice::setRotation(VROQuaternion rotation) {
    _rotationX.store(rotation.X);
    _rotationY.store(rotation.Y);
    _rotationZ.store(rotation.Z);
    _rotationW.store(rotation.W);
}

bool VROSoundVoice::consumeEnd() {
    const uint32_t ends = _ends.load();
    if (ends == _consumedEnds) {
        return false;
    }
    _consumedEnds = ends;
    if (_endedStart.load() == _starts.load()) {
        _playing.store(false);
    }
    return true;
}

#pragma mark - Audio Thread

bool VROSoundVoice::render(float *const *output, size_t frameCount) {
    const int outputChannels = getOutputChannelCount(_type);
    const size_t clipFrames = _clip->frameCount();

    const int64_t seekFrame = _seekFrame.exchange(-1);
    if (seekFrame >= 0) {
        _cursor = (size_t) seekFrame;
        _ended = false;
    }
    const uint32_t starts = _starts.load();
    if (starts != _renderedStart) {
        _renderedStart = starts;
        if (_ended) {
            _ended = false;
            _cursor = 0;
        }
    }

    const bool playing = _playing.load() && !_ended;
    const float target = playing ? _gain.load() : 0.0f;
    if (frameCount == 0 || clipFrames == 0 || (!playing && _level == 0)) {
        _level = 0;
        for (int c = 0; c < outputChannels; c++) {
            memset(output[c], 0, frameCount * sizeof(float));
        }
        return false;
    }
    if (_cursor == 0 && _level == 0) {
        // The start of a clip is not faded in: that would dull its attack.
        _level = target;
    }
    if (_type == VROSoundType::SoundField) {
        updateRotationMatrix();
    }

    const float levelStep = (target - _level) / (float) frameCount;
    size_t rendered = 0;
    while (rendered < frameCount) {
        if (_cursor >= clipFrames) {
            if (!_loop.load()) {
                break;
            }
            _cursor = 0;
        }
        const size_t count = std::min(frameCount - rendered, clipFrames - _cursor);
        mix(output, rendered, count, _level + levelStep * rendered, levelStep);
        rendered += count;
        _cursor += count;
    }

    if (rendered == frameCount) {
        _level = target;
        return true;
    }
    for (int c = 0; c < outputChannels; c++) {
        memset(output[c] + rendered, 0, (frameCount - rendered) * sizeof(float));
    }
    _level = 0;
    _ended = true;
    _endedStart.store(_renderedStart);
    _ends.fetch_add(1);
    if (_onEnd) {
        _onEnd();
    }
    return rendered > 0;
}

void VROSoundVoice::mix(float *const *output, size_t offset, size_t frameCount,
                        float level, float levelStep) {
    const std::vector<std::vector<float>> &channels = _clip->channels;

    if (_type == VROSoundType::Spatial) {
        float *out = output[0] + offset;
        const float scale = 1.0f / (float) channels.size();
        for (size_t i = 0; i < frameCount; i++) {
            float sum = 0;
            for (const std::vector<float> &channel : channels) {
                sum += channel[_cursor + i];
            }
            out[i] = sum * scale * (level + levelStep * i);
        }
    } else if (_type == VROSoundType::SoundField) {
        // ACN order: W, then the first order components along Y (left), Z (up) and
        // X (front). A rotation leaves W alone and turns the other three as a vector.
        const float *w = channels[0].data() + _cursor;
        const float *left = channels[1].data() + _cursor;
        const float *up = channels[2].data() + _cursor;
        const float *front = channels[3].data() + _cursor;
        for (size_t i = 0; i < frameCount; i++) {
            const float gain = level + levelStep * i;
            const float x = -left[i], y = up[i], z = -front[i];
            output[0][offset + i] = gain * w[i];
            output[1][offset + i] = -gain * (_matrix[0] * x + _matrix[1] * y + _matrix[2] * z);
            output[2][offset + i] =  gain * (_matrix[3] * x + _matrix[4] * y + _matrix[5] * z);
            output[3][offset + i] = -gain * (_matrix[6] * x + _matrix[7] * y + _matrix[8] * z);
        }
    } else {
        const float *left = channels[0].data() + _cursor;
        const float *right = channels[channels.size() > 1 ? 1 : 0].data() + _cursor;
        for (size_t i = 0; i < frameCount; i++) {
            const float gain = level + levelStep * i;
            output[0][offset + i] = gain * left[i];
            output[1][offset + i] = gain * right[i];
        }
    }
}

void VROSoundVoice::updateRotationMatrix() {
    float x = _rotationX.load(), y = _rotationY.load(), z = _rotationZ.load(), w = _rotationW.load();
    const float length = std::sqrt(x * x + y * y + z * z + w * w);
    if (!(length > 1e-6f)) {
        return;
    }
    x /= length; y /= length; z /= length; w /= length;

    // Row major, applied to column vectors.
    _matrix[0] = 1 - 2 * (y * y + z * z);
    _matrix[1] = 2 * (x * y - z * w);
    _matrix[2] = 2 * (x * z + y * w);
    _matrix[3] = 2 * (x * y + z * w);
    _matrix[4] = 1 - 2 * (x * x + z * z);
    _matrix[5] = 2 * (y * z - x * w);
    _matrix[6] = 2 * (x * z - y * w);
    _matrix[7] = 2 * (y * z + x * w);
    _matrix[8] = 1 - 2 * (x * x + y * y);
}
