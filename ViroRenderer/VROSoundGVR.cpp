//
//  VROSoundGVR.cpp
//  ViroRenderer
//
//  Created by Andy Chu on 1/26/17.
//  Copyright © 2017 Viro Media. All rights reserved.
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


#include "VROSoundGVR.h"
#include "VROSoundDataGVR.h"
#include "VROLog.h"
#include "VROPlatformUtil.h"
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include "vr/gvr/capi/include/gvr_audio.h"

std::shared_ptr<VROSoundGVR> VROSoundGVR::create(std::string resource, VROResourceType resourceType,
                                                 std::shared_ptr<gvr::AudioApi> gvrAudio,
                                                 VROSoundType type) {
    std::shared_ptr<VROSoundGVR> sound = std::make_shared<VROSoundGVR>(resource, resourceType, gvrAudio,
                                                                       type);
    sound->setup();
    return sound;
}

std::shared_ptr<VROSoundGVR> VROSoundGVR::create(std::shared_ptr<VROSoundData> data,
                                                 std::shared_ptr<gvr::AudioApi> gvrAudio,
                                                 VROSoundType type) {
    std::shared_ptr<VROSoundGVR> sound = std::make_shared<VROSoundGVR>(data, gvrAudio, type);
    sound->setup();
    return sound;
}

// One-shot state for one audio engine: the clips decoded into it, and the sources
// still sounding for each clip, oldest first.
namespace {
struct VROOneShotState {
    std::set<std::string> preloaded;
    std::map<std::string, std::deque<int>> voices;
};
std::mutex sOneShotMutex;
// Keyed by the engine itself, not its address: a new engine (the headset view entered
// again) can be allocated where an old one was, and must not inherit its clips or voices.
std::map<std::weak_ptr<gvr::AudioApi>, VROOneShotState,
         std::owner_less<std::weak_ptr<gvr::AudioApi>>> sOneShotStates;
}

bool VROSoundGVR::isOneShotClip(std::shared_ptr<gvr::AudioApi> gvrAudio, const std::string &path) {
    if (!gvrAudio || path.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(sOneShotMutex);
    auto it = sOneShotStates.find(std::weak_ptr<gvr::AudioApi>(gvrAudio));
    return it != sOneShotStates.end() && it->second.preloaded.count(path) > 0;
}

bool VROSoundGVR::playOneShot(std::shared_ptr<VROSoundData> data,
                              std::shared_ptr<gvr::AudioApi> gvrAudio,
                              VROSoundType type,
                              VROVector3f position,
                              float volume,
                              VROSoundRolloffModel rolloffModel,
                              float minDistance,
                              float maxDistance) {
    if (!data || !gvrAudio || type == VROSoundType::SoundField) {
        return false;
    }
    // Not loaded yet: say so now, rather than accept the cue and drop it later.
    if (data->getLocalFilePath().empty()) {
        pwarn("One-shot sound skipped: its data is not loaded yet");
        return false;
    }
    std::weak_ptr<gvr::AudioApi> gvrAudio_w = gvrAudio;
    VROPlatformDispatchAsyncBackground([data, gvrAudio_w, type, position, volume, rolloffModel,
                                        minDistance, maxDistance] {
        std::shared_ptr<gvr::AudioApi> audio = gvrAudio_w.lock();
        if (!audio) {
            return;
        }
        std::string path = data->getLocalFilePath();
        if (path.empty()) {
            pwarn("One-shot sound skipped: its data is not loaded yet");
            return;
        }
#if !VRO_PLATFORM_ANDROID
        // As in play(): GVR on iOS does not take the file:// prefix.
        if (path.compare(0, 7, "file://") == 0) {
            path = path.substr(7);
        }
#endif

        // One play at a time: they share the voice lists, and decoding a clip twice
        // because two plays of it raced would be wasted work.
        std::lock_guard<std::mutex> lock(sOneShotMutex);
        for (auto it = sOneShotStates.begin(); it != sOneShotStates.end();) {
            it = it->first.expired() ? sOneShotStates.erase(it) : std::next(it);
        }
        VROOneShotState &state = sOneShotStates[gvrAudio_w];
        if (state.preloaded.insert(path).second) {
            // Decoded into memory once. If it fails the clip still plays, streamed.
            if (!audio->PreloadSoundfile(path)) {
                pwarn("One-shot sound [%s] could not be preloaded and will be streamed", path.c_str());
            }
        }

        // Forget the sources that have finished: the engine reports a source that has
        // stopped as invalid. Stopping one is what releases it, as play() does.
        std::deque<int> &voices = state.voices[path];
        for (auto it = voices.begin(); it != voices.end();) {
            if (!audio->IsSourceIdValid(*it)) {
                audio->StopSound(*it);
                it = voices.erase(it);
            } else {
                ++it;
            }
        }
        while ((int) voices.size() >= kMaxOneShotVoices) {
            audio->StopSound(voices.front());
            voices.pop_front();
        }

        audio->Resume();
        int audioId = type == VROSoundType::Spatial ? audio->CreateSoundObject(path)
                                                    : audio->CreateStereoSound(path);
        if (audioId < 0) {
            pwarn("One-shot sound [%s] could not be created", path.c_str());
            return;
        }
        audio->SetSoundVolume(audioId, volume);
        if (type == VROSoundType::Spatial) {
            gvr_audio_distance_rolloff_type gvrRolloff = GVR_AUDIO_ROLLOFF_NONE;
            if (rolloffModel == VROSoundRolloffModel::Linear) {
                gvrRolloff = GVR_AUDIO_ROLLOFF_LINEAR;
            } else if (rolloffModel == VROSoundRolloffModel::Logarithmic) {
                gvrRolloff = GVR_AUDIO_ROLLOFF_LOGARITHMIC;
            }
            audio->SetSoundObjectPosition(audioId, position.x, position.y, position.z);
            audio->SetSoundObjectDistanceRolloffModel(audioId, gvrRolloff, minDistance, maxDistance);
        }
        audio->PlaySound(audioId, false);
        voices.push_back(audioId);
    });
    return true;
}

VROSoundGVR::VROSoundGVR(std::string resource, VROResourceType resourceType,
                         std::shared_ptr<gvr::AudioApi> gvrAudio,
                         VROSoundType type) :
    _gvrAudio(gvrAudio) {
    _type = type;
    std::shared_ptr<VROSoundDataGVR> data = VROSoundDataGVR::create(resource, resourceType);
    _data = std::dynamic_pointer_cast<VROSoundData>(data);
    _gvrRolloffType = GVR_AUDIO_ROLLOFF_NONE;
}

VROSoundGVR::VROSoundGVR(std::shared_ptr<VROSoundData> data, std::shared_ptr<gvr::AudioApi> gvrAudio,
                         VROSoundType type) :
    _data(data),
    _gvrAudio(gvrAudio) {
    _type = type;
    _gvrRolloffType = GVR_AUDIO_ROLLOFF_NONE;
}

VROSoundGVR::~VROSoundGVR() {
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (!gvrAudio) {
        return;
    }
    
    if (gvrAudio && gvrAudio->IsSoundPlaying(_audioId)) {
        gvrAudio->PauseSound(_audioId);
    }
    if (gvrAudio && _data) {
        // Keep a clip that one-shots play decoded in the engine: they rely on it.
        // One-shots key a clip by the path GVR is given, which on iOS has no file://
        // prefix.
        std::string path = _data->getLocalFilePath();
        std::string oneShotPath = path;
#if !VRO_PLATFORM_ANDROID
        if (oneShotPath.compare(0, 7, "file://") == 0) {
            oneShotPath = oneShotPath.substr(7);
        }
#endif
        if (!isOneShotClip(gvrAudio, oneShotPath)) {
            gvrAudio->UnloadSoundfile(path);
        }
    }
}

void VROSoundGVR::setup() {
    // The data says it is ready through dataIsReady(), at once if it already is and
    // from the thread its load finishes on otherwise; the file is preloaded there.
    _data->setDelegate(shared_from_this());
}

void VROSoundGVR::play() {
    if (!_ready) {
        pwarn("VROSoundGVR play() called before it's ready.");
        return;
    }
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (!gvrAudio) {
        return;
    }

    gvrAudio->Resume();

    // Check if a loaded sound has become invalid; if so, we need
    // to stop it (to destroy it), and reload it
    if (_audioId != -1 && !gvrAudio->IsSourceIdValid(_audioId)) {
        gvrAudio->StopSound(_audioId);
        _audioId = -1;
    }

    // create the sound if it hasn't been created yet.
    if (_audioId == -1) {

        // For some reason GVR behaves differently between iOS and Android where on iOS it does not
        // like the path starting with "file://" whereas their Android API does want it, so remove the
        // "file://" prefix only on iOS
#if VRO_PLATFORM_ANDROID
        std::string path = _data->getLocalFilePath();
#else
        std::string path = _data->getLocalFilePath().substr(7);
#endif
        switch (_type) {
            case VROSoundType::Normal:
                _audioId = gvrAudio->CreateStereoSound(path);
                break;
            case VROSoundType::Spatial:
                _audioId = gvrAudio->CreateSoundObject(path);
                break;
            case VROSoundType::SoundField:
                _audioId = gvrAudio->CreateSoundfield(path);
                break;
        }

        setProperties();
        gvrAudio->PlaySound(_audioId, _loop);
    }
    else {
        gvrAudio->ResumeSound(_audioId);
    }

    _paused = false;
}

void VROSoundGVR::pause() {
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (!gvrAudio) {
        return;
    }
    if (_audioId != -1) {
        gvrAudio->PauseSound(_audioId);
        _paused = true;
    }
}

void VROSoundGVR::setVolume(float volume) {
    _volume = volume;
    
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _audioId != -1) {
        if (!_muted) {
            gvrAudio->SetSoundVolume(_audioId, volume);
        }
    }
}

void VROSoundGVR::setMuted(bool muted) {
    _muted = muted;
    
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _audioId != -1) {
        if (muted) {
            gvrAudio->SetSoundVolume(_audioId, 0);
        } else {
            gvrAudio->SetSoundVolume(_audioId, _volume);
        }
    }
}

void VROSoundGVR::setLoop(bool loop) {
    if (loop == _loop) {
        return;
    }

    _loop = loop;
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _audioId != -1) {
        // We have to stop the sound and recreate it to change the
        // _loop setting
        gvrAudio->StopSound(_audioId);
        if (!_paused) {
            play();
        }
    }
}

void VROSoundGVR::seekToTime(float seconds) {
    // no-op: GVR doesn't support this yet
}

void VROSoundGVR::setRotation(VROQuaternion rotation) {
    _rotation = rotation;
    
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _audioId != -1 && _type == VROSoundType::SoundField) {
        gvrAudio->SetSoundfieldRotation(_audioId,
                                         {rotation.X, rotation.Y, rotation.Z, rotation.W});
    }
}

void VROSoundGVR::setPosition(VROVector3f position) {
    _position = position;
}

VROVector3f VROSoundGVR::getPosition() {
    return _position;
}

void VROSoundGVR::setTransformedPosition(VROVector3f transformedPosition) {
    _transformedPosition = transformedPosition;
    
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _audioId != -1 && _type == VROSoundType::Spatial) {
        gvrAudio->SetSoundObjectPosition(_audioId, _transformedPosition.x, _transformedPosition.y,
                                          _transformedPosition.z);
    }
}

void VROSoundGVR::setDistanceRolloffModel(VROSoundRolloffModel model, float minDistance,
                                              float maxDistance) {
    _rolloffModel = model;
    _rolloffMinDistance = minDistance;
    _rolloffMaxDistance = maxDistance;
    
    switch(model) {
        case VROSoundRolloffModel::Linear:
            _gvrRolloffType = GVR_AUDIO_ROLLOFF_LINEAR;
            break;
        case VROSoundRolloffModel::Logarithmic:
            _gvrRolloffType = GVR_AUDIO_ROLLOFF_LOGARITHMIC;
            break;
        case VROSoundRolloffModel::None:
            _gvrRolloffType = GVR_AUDIO_ROLLOFF_NONE;
            break;
    }
    
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _audioId != -1 && _type == VROSoundType::Spatial) {
        gvrAudio->SetSoundObjectDistanceRolloffModel(_audioId, (gvr_audio_distance_rolloff_type) _gvrRolloffType,
                                                      _rolloffMinDistance, _rolloffMaxDistance);
    }
}

void VROSoundGVR::setDelegate(std::shared_ptr<VROSoundDelegateInternal> delegate) {
    _delegate = delegate;
    if (_ready && _delegate) {
        _delegate->soundIsReady();
    }
}

void VROSoundGVR::dataIsReady() {
    // Decode the file into the audio engine before saying the sound is ready, so
    // that play() starts from memory. This used to happen only when the data was
    // ready by the time setup() ran.
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (gvrAudio && _data) {
        gvrAudio->PreloadSoundfile(_data->getLocalFilePath());
    }
    _ready = true;
    if (_delegate) {
        _delegate->soundIsReady();
    }
}

void VROSoundGVR::dataError(std::string error) {
    if (_delegate) {
        _delegate->soundDidFail(error);
    }
}

void VROSoundGVR::setProperties() {
    if (_audioId == -1) {
        return;
    }
    std::shared_ptr<gvr::AudioApi> gvrAudio = _gvrAudio.lock();
    if (!gvrAudio) {
        return;
    }

    gvrAudio->SetSoundVolume(_audioId, _muted ? 0 : _volume);
    
    if (_type == VROSoundType::Spatial) {
        gvrAudio->SetSoundObjectPosition(_audioId, _transformedPosition.x, _transformedPosition.y,
                                          _transformedPosition.z);
        gvrAudio->SetSoundObjectDistanceRolloffModel(_audioId, (gvr_audio_distance_rolloff_type) _gvrRolloffType,
                                                      _rolloffMinDistance, _rolloffMaxDistance);
    } else if (_type == VROSoundType::SoundField) {
        gvrAudio->SetSoundfieldRotation(_audioId,
                                         {_rotation.X, _rotation.Y, _rotation.Z, _rotation.W});
    }
}
