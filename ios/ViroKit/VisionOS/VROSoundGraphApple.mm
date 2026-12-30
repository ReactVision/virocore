//
//  VROSoundGraphApple.mm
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

#include "VROSoundGraphApple.h"
#include <algorithm>
#include "VRODefines.h"
#include "VROLog.h"
#include "VROSoundEngineApple.h"
#include "VROSoundFileApple.h"

#if __has_feature(objc_arc)
#error "VROSoundGraphApple.mm retains and releases by hand: build it with -fno-objc-arc"
#endif

// Clips are decoded at this rate and the environment node runs at it. The main mixer
// converts to the rate of the output device, so a route change leaves the sources alone.
static const double kSampleRate = 48000;

// The share of reverb in a Spatial source in a room that absorbs nothing, where 1 would
// leave no direct sound.
static const float kMaxReverbBlend = 0.35f;

/*
 Tells the graph's queue that a voice has ended. Merging into a dispatch source neither
 locks nor allocates, so the audio thread can do it.
 */
class VROSoundEndSignal {
public:
    VROSoundEndSignal(dispatch_queue_t queue, std::function<void()> handler) {
        _source = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_ADD, 0, 0, queue);
        dispatch_source_set_event_handler(_source, ^{
            handler();
        });
        dispatch_resume(_source);
    }
    ~VROSoundEndSignal() {
        dispatch_source_cancel(_source);
        dispatch_release(_source);
    }
    void send() {
        dispatch_source_merge_data(_source, 1);
    }
private:
    dispatch_source_t _source;
};

#pragma mark - VROSoundGraph

VROSoundGraph::VROSoundGraph() {
    _queue = dispatch_queue_create("com.viro.sound", DISPATCH_QUEUE_SERIAL);
    _decodeQueue = dispatch_queue_create("com.viro.sound.decode", DISPATCH_QUEUE_SERIAL);
}

VROSoundGraph::~VROSoundGraph() {
    // shutdown() has already run: VROSoundEngineApple queues it when it is destroyed.
    _endSignal.reset();
    dispatch_release(_decodeQueue);
    dispatch_release(_queue);
}

void VROSoundGraph::async(Task task) {
    std::shared_ptr<VROSoundGraph> graph = shared_from_this();
    dispatch_async(_queue, ^{
        @autoreleasepool {
            task(*graph);
        }
    });
}

void VROSoundGraph::sync(const Task &task) {
    const Task *taskPointer = &task;
    VROSoundGraph *graph = this;
    dispatch_sync(_queue, ^{
        @autoreleasepool {
            (*taskPointer)(*graph);
        }
    });
}

void VROSoundGraph::waitUntilIdle() {
    // A decode hands its result to _queue before the next one starts.
    dispatch_sync(_decodeQueue, ^{});
    dispatch_sync(_queue, ^{});
}

void VROSoundGraph::decode(std::string file, bool keep,
                           std::function<void(VROSoundGraph &, std::shared_ptr<const VROSoundClip>,
                                              std::string)> onDecoded) {
    std::shared_ptr<VROSoundGraph> graph = shared_from_this();
    dispatch_async(_decodeQueue, ^{
        @autoreleasepool {
            std::string error;
            std::shared_ptr<const VROSoundClip> clip = graph->_clips[file].lock();
            if (!clip) {
                clip = VRODecodeSoundFile(file, kSampleRate, &error);
                for (auto it = graph->_clips.begin(); it != graph->_clips.end();) {
                    it = it->second.expired() ? graph->_clips.erase(it) : std::next(it);
                }
                if (clip) {
                    graph->_clips[file] = clip;
                }
            }
            if (clip && keep) {
                graph->_keptClips[file] = clip;
            }
            graph->async([clip, error, onDecoded](VROSoundGraph &graph) {
                onDecoded(graph, clip, error);
            });
        }
    });
}

#pragma mark - Engine

static std::string VROErrorString(NSError *error) {
    NSString *description = [error localizedDescription];
    return description ? std::string([description UTF8String]) : "unknown error";
}

static std::string VROExceptionString(NSException *exception) {
    NSString *reason = [exception reason];
    return reason ? std::string([reason UTF8String]) : "unknown exception";
}

// The new node is attached but not connected. This and connectToMixer raise what AVAudioEngine
// raises.
AVAudioEnvironmentNode *VROSoundGraph::newEnvironment() {
    AVAudioEnvironmentNode *environment = [[[AVAudioEnvironmentNode alloc] init] autorelease];
    [_engine attachNode:environment];
#if VRO_PLATFORM_MACOS
    // Detecting the output is not possible in manual rendering mode.
    environment.outputType = isManual() ? AVAudioEnvironmentOutputTypeHeadphones
                                        : AVAudioEnvironmentOutputTypeAuto;
#else
    // The headset's speakers sit at the ears.
    environment.outputType = AVAudioEnvironmentOutputTypeHeadphones;
#endif
    // The listener stays at the origin and turns; sources are placed relative to it.
    environment.listenerPosition = AVAudioMake3DPoint(0, 0, 0);
    return environment;
}

void VROSoundGraph::connectToMixer(AVAudioEnvironmentNode *environment) {
    [_engine connect:environment
                  to:[_engine mainMixerNode]
              format:[[[AVAudioFormat alloc] initStandardFormatWithSampleRate:kSampleRate
                                                                     channels:2] autorelease]];
}

/*
 Create the engine and its fixed nodes. AVAudioEngine raises an exception, rather than
 returning an error, for a graph it cannot build; here and in attach() that becomes an
 error so that a machine without audio keeps rendering.
 */
bool VROSoundGraph::prepare(std::string *error) {
    if (_shutdown) {
        *error = "The sound engine has been shut down";
        return false;
    }
    if (_environment) {
        return true;
    }
    @try {
        if (!_engine) {
            _engine = [[AVAudioEngine alloc] init];
        }
        if (isManual()) {
            AVAudioFormat *format = [[[AVAudioFormat alloc]
                                      initStandardFormatWithSampleRate:_manualSampleRate
                                                              channels:2] autorelease];
            NSError *modeError = nil;
            if (![_engine enableManualRenderingMode:AVAudioEngineManualRenderingModeOffline
                                             format:format
                                  maximumFrameCount:_manualFrameCount
                                              error:&modeError]) {
                *error = "Manual rendering is unavailable: " + VROErrorString(modeError);
                return false;
            }
        } else if (!connectOutput(error)) {
            return false;
        }

        AVAudioEnvironmentNode *environment = newEnvironment();
        connectToMixer(environment);
        _environment = [environment retain];
    } @catch (NSException *exception) {
        *error = "Failed to build the sound engine: " + VROExceptionString(exception);
        return false;
    }

    if (!isManual()) {
        std::weak_ptr<VROSoundGraph> graph_w = shared_from_this();
        _observers = [[NSMutableArray alloc] init];
        // Posted on a queue of AVFoundation's, on which the engine must not be released:
        // only a hop to our queue happens there.
        id observer = [[NSNotificationCenter defaultCenter]
                       addObserverForName:AVAudioEngineConfigurationChangeNotification
                                   object:_engine
                                    queue:nil
                               usingBlock:^(NSNotification *notification) {
            std::shared_ptr<VROSoundGraph> graph = graph_w.lock();
            if (graph) {
                graph->async([](VROSoundGraph &graph) {
                    graph.outputChanged();
                });
            }
        }];
        [_observers addObject:observer];
        observeInterruptions();
    }
    setListener(_listenerPosition, _listenerForward, _listenerUp);
    applyRoom();
    return true;
}

/*
 Connect the main mixer to the output device in the device's current format. Fails where
 there is no device, which shows as a format with no channels.
 */
bool VROSoundGraph::connectOutput(std::string *error) {
#if VRO_PLATFORM_VISION
    // The system would place this app's output in the room a second time, on top of the
    // environment node. Leave the session alone if the app has made its own choice.
    AVAudioSession *session = [AVAudioSession sharedInstance];
    if (session.intendedSpatialExperience == AVAudioSessionSpatialExperienceHeadTracked) {
        NSError *sessionError = nil;
        if (![session setIntendedSpatialExperience:AVAudioSessionSpatialExperienceBypassed
                                           options:nil
                                             error:&sessionError]) {
            pwarn("The system keeps spatializing the app's audio, so sounds may be misplaced: %s",
                  VROErrorString(sessionError).c_str());
        }
    }
#endif
    AVAudioFormat *device = [[_engine outputNode] outputFormatForBus:0];
    if (device.sampleRate <= 0 || device.channelCount == 0) {
        *error = "No audio output device";
        return false;
    }
    AVAudioFormat *format = [[[AVAudioFormat alloc]
                              initStandardFormatWithSampleRate:device.sampleRate
                                                      channels:std::min<AVAudioChannelCount>(device.channelCount, 2)]
                             autorelease];
    [_engine connect:[_engine mainMixerNode] to:[_engine outputNode] format:format];
    _outputConnected = true;
    return true;
}

bool VROSoundGraph::start(std::string *error) {
    // While suspended the sources wait in the engine; setSuspended(false) starts it.
    if (_suspended || [_engine isRunning]) {
        return true;
    }
    @try {
        // The device went away and may be back.
        if (!isManual() && !_outputConnected && !connectOutput(error)) {
            return false;
        }
        NSError *startError = nil;
        [_engine prepare];
        if (![_engine startAndReturnError:&startError]) {
            *error = "Failed to start the sound engine: " + VROErrorString(startError);
            return false;
        }
    } @catch (NSException *exception) {
        *error = "Failed to start the sound engine: " + VROExceptionString(exception);
        return false;
    }
    return true;
}

/*
 The output device changed: the engine has stopped itself. The voices keep their
 positions, so playback carries on where it was.
 */
void VROSoundGraph::outputChanged() {
    if (!_environment || _shutdown) {
        return;
    }
    std::string error;
    [_engine stop];
    _outputConnected = false;
    if (!_sources.empty() && !start(&error)) {
        pwarn("Sound stopped with the audio device: %s", error.c_str());
    }
}

void VROSoundGraph::observeInterruptions() {
#if VRO_PLATFORM_VISION
    std::weak_ptr<VROSoundGraph> graph_w = shared_from_this();
    id observer = [[NSNotificationCenter defaultCenter]
                   addObserverForName:AVAudioSessionInterruptionNotification
                               object:[AVAudioSession sharedInstance]
                                queue:nil
                           usingBlock:^(NSNotification *notification) {
        NSNumber *type = [[notification userInfo] objectForKey:AVAudioSessionInterruptionTypeKey];
        std::shared_ptr<VROSoundGraph> graph = graph_w.lock();
        if (graph && [type unsignedIntegerValue] == AVAudioSessionInterruptionTypeEnded) {
            graph->async([](VROSoundGraph &graph) {
                graph.outputChanged();
            });
        }
    }];
    [_observers addObject:observer];
#endif
}

void VROSoundGraph::setSuspended(bool suspended) {
    _suspended = suspended;
    if (!_environment) {
        return;
    }
    std::string error;
    if (suspended) {
        [_engine pause];
    } else if (!_sources.empty() && !start(&error)) {
        pwarn("%s", error.c_str());
    }
}

void VROSoundGraph::shutdown() {
    _shutdown = true;
    for (id observer in _observers) {
        [[NSNotificationCenter defaultCenter] removeObserver:observer];
    }
    [_observers release];
    _observers = nil;

    [_engine stop];
    _oneShots.clear();
    while (!_sources.empty()) {
        remove(_sources.back());
    }
    [_environment release];
    _environment = nil;
    [_engine release];
    _engine = nil;
}

#pragma mark - Sources

void VROSoundGraph::setClip(std::shared_ptr<VROSoundSource> source,
                            std::shared_ptr<const VROSoundClip> clip, std::string *error) {
    if (!clip) {
        return;
    }
    if (!VROSoundVoice::supportsChannelCount(source->type, clip->channels.size())) {
        *error = "A sound with " + std::to_string(clip->channels.size()) + " channels cannot play as a " +
            (source->type == VROSoundType::SoundField
                 ? "sound field, which needs the 4 channels of first order ambisonics (ACN, SN3D)"
                 : "stereo sound");
        return;
    }
    if (!_endSignal) {
        std::weak_ptr<VROSoundGraph> graph_w = shared_from_this();
        _endSignal = std::make_shared<VROSoundEndSignal>(_queue, [graph_w] {
            std::shared_ptr<VROSoundGraph> graph = graph_w.lock();
            if (graph) {
                graph->sourcesEnded();
            }
        });
    }
    std::shared_ptr<VROSoundEndSignal> signal = _endSignal;
    source->voice = std::make_shared<VROSoundVoice>(clip, source->type, [signal] {
        signal->send();
    });
    source->voice->setLoop(source->loop);
    source->voice->setRotation(source->rotation);
    applySeek(*source);
    applyGainAndPosition(*source);
    if (source->playing) {
        play(source);
    }
}

void VROSoundGraph::play(std::shared_ptr<VROSoundSource> source) {
    source->playing = true;
    if (!source->voice || _shutdown) {
        return;
    }
    std::string error;
    if (!attach(source, &error) || !start(&error)) {
        source->playing = false;
        pwarn("%s", error.c_str());
        if (source->onError) {
            source->onError(error);
        }
        return;
    }
    source->voice->start();
}

void VROSoundGraph::pause(std::shared_ptr<VROSoundSource> source) {
    source->playing = false;
    if (source->voice) {
        source->voice->pause();
    }
}

bool VROSoundGraph::attach(std::shared_ptr<VROSoundSource> source, std::string *error) {
    if (source->node) {
        return true;
    }
    if (!prepare(error)) {
        return false;
    }

    AVAudioFormat *format;
    if (source->type == VROSoundType::SoundField) {
        AVAudioChannelLayout *layout = [[[AVAudioChannelLayout alloc]
                                         initWithLayoutTag:kAudioChannelLayoutTag_HOA_ACN_SN3D | 4] autorelease];
        format = [[[AVAudioFormat alloc] initStandardFormatWithSampleRate:kSampleRate
                                                            channelLayout:layout] autorelease];
    } else {
        format = [[[AVAudioFormat alloc]
                   initStandardFormatWithSampleRate:kSampleRate
                                           channels:VROSoundVoice::getOutputChannelCount(source->type)] autorelease];
    }

    std::shared_ptr<VROSoundVoice> voice = source->voice;
    const UInt32 channelCount = (UInt32) VROSoundVoice::getOutputChannelCount(source->type);
    AVAudioSourceNode *node = [[AVAudioSourceNode alloc]
                               initWithFormat:format
                                  renderBlock:^OSStatus(BOOL *isSilence, const AudioTimeStamp *timestamp,
                                                        AVAudioFrameCount frameCount,
                                                        AudioBufferList *outputData) {
        if (outputData->mNumberBuffers != channelCount) {
            return kAudio_ParamError;
        }
        float *channels[4];
        for (UInt32 c = 0; c < channelCount; c++) {
            channels[c] = (float *) outputData->mBuffers[c].mData;
        }
        *isSilence = !voice->render(channels, frameCount);
        return noErr;
    }];

    AVAudioEnvironmentNode *environment = nil;
    @try {
        [_engine attachNode:node];
        if (source->type == VROSoundType::SoundField) {
            environment = newEnvironment();
            orient(environment);
        } else if (source->type == VROSoundType::Spatial) {
            environment = _environment;
        }
        AVAudioNode *destination = environment;
        if (!destination) {
            destination = [_engine mainMixerNode];
        }
        [_engine connect:node to:destination format:format];
        if (environment) {
            node.renderingAlgorithm = AVAudio3DMixingRenderingAlgorithmAuto;
            node.sourceMode = source->type == VROSoundType::SoundField
                                  ? AVAudio3DMixingSourceModeAmbienceBed
                                  : AVAudio3DMixingSourceModeSpatializeIfMono;
        }
        if (environment && environment != _environment) {
            connectToMixer(environment);
        }
    } @catch (NSException *exception) {
        *error = "The sound engine refused the sound: " + VROExceptionString(exception);
        if (node.engine) {
            [_engine detachNode:node];
        }
        [node release];
        if (environment && environment != _environment) {
            [_engine detachNode:environment];
        }
        return false;
    }
    source->node = node;
    if (environment != _environment) {
        source->environment = [environment retain];
    }
    _sources.push_back(source);
    applyGainAndPosition(*source);
    return true;
}

void VROSoundGraph::detach(VROSoundSource &source) {
    if (source.node) {
        [_engine detachNode:source.node];
        [source.node release];
        source.node = nil;
    }
    if (source.environment) {
        [_engine detachNode:source.environment];
        [source.environment release];
        source.environment = nil;
    }
}

void VROSoundGraph::remove(std::shared_ptr<VROSoundSource> source) {
    source->playing = false;
    if (source->voice) {
        source->voice->pause();
    }
    detach(*source);
    _sources.erase(std::remove(_sources.begin(), _sources.end(), source), _sources.end());
}

void VROSoundGraph::playOneShot(const std::string &file, std::shared_ptr<VROSoundSource> source) {
    std::deque<std::shared_ptr<VROSoundSource>> &voices = _oneShots[file];
    while (voices.size() >= (size_t) VROSoundEngineApple::kMaxOneShotVoices) {
        remove(voices.front());
        voices.pop_front();
    }
    play(source);
    if (source->node) {
        voices.push_back(source);
    }
}

void VROSoundGraph::sourcesEnded() {
    // onFinish and remove() can change _sources.
    const std::vector<std::shared_ptr<VROSoundSource>> sources = _sources;
    for (const std::shared_ptr<VROSoundSource> &source : sources) {
        if (source->voice->consumeEnd() && source->onFinish) {
            source->onFinish();
        }
    }
    for (auto &oneShots : _oneShots) {
        std::deque<std::shared_ptr<VROSoundSource>> &voices = oneShots.second;
        for (auto it = voices.begin(); it != voices.end();) {
            if ((*it)->voice->isStopped()) {
                remove(*it);
                it = voices.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void VROSoundGraph::applySeek(VROSoundSource &source) {
    if (source.voice && source.seekSeconds >= 0) {
        source.voice->seekToFrame((size_t) (source.seekSeconds * kSampleRate));
        source.seekSeconds = -1;
    }
}

/*
 The environment node is not left to attenuate: none of its distance models reaches zero
 at a maximum distance or has no attenuation at all (rolloffFactor must be above zero).
 Its models all have unity gain up to referenceDistance, which is 1 m by default, so a
 source is placed in its direction from the listener but never more than 1 m away, and
 the rolloff is applied to its samples.
 */
void VROSoundGraph::applyGainAndPosition(VROSoundSource &source) {
    float gain = source.muted ? 0 : source.volume;
    VROVector3f offset(0, 0, -1);  // for a SoundField: north of the bed is world -Z
    if (source.type == VROSoundType::Spatial) {
        offset = source.position - _listenerPosition;
        const float distance = offset.magnitude();
        gain *= VROSoundRolloffGain(source.rolloffModel, distance, source.minDistance, source.maxDistance);
        if (distance > 1) {
            offset = offset * (1 / distance);
        }
    }
    if (source.voice) {
        source.voice->setGain(gain);
    }
    if (source.node && source.type != VROSoundType::Normal) {
        source.node.position = AVAudioMake3DPoint(offset.x, offset.y, offset.z);
        source.node.reverbBlend = source.type == VROSoundType::Spatial ? _reverbBlend : 0;
    }
}

void VROSoundGraph::orient(AVAudioEnvironmentNode *environment) {
    environment.listenerVectorOrientation =
        AVAudioMake3DVectorOrientation(AVAudioMake3DVector(_listenerForward.x, _listenerForward.y, _listenerForward.z),
                                       AVAudioMake3DVector(_listenerUp.x, _listenerUp.y, _listenerUp.z));
}

void VROSoundGraph::setListener(VROVector3f position, VROVector3f forward, VROVector3f up) {
    const bool moved = position.x != _listenerPosition.x || position.y != _listenerPosition.y ||
                       position.z != _listenerPosition.z;
    _listenerPosition = position;
    _listenerForward = forward;
    _listenerUp = up;
    orient(_environment);
    for (const std::shared_ptr<VROSoundSource> &source : _sources) {
        orient(source->environment);
    }
    if (moved) {
        for (const std::shared_ptr<VROSoundSource> &source : _sources) {
            applyGainAndPosition(*source);
        }
    }
}

void VROSoundGraph::setRoom(VROSoundRoom room) {
    _room = room;
    _reverbBlend = room.reflectance * kMaxReverbBlend;
    applyRoom();
    for (const std::shared_ptr<VROSoundSource> &source : _sources) {
        applyGainAndPosition(*source);
    }
}

void VROSoundGraph::applyRoom() {
    if (!_environment) {
        return;
    }
    AVAudioEnvironmentReverbParameters *reverb = _environment.reverbParameters;
    reverb.enable = _reverbBlend > 0;
    if (_reverbBlend <= 0) {
        return;
    }
    // Apple does not document the presets' decay times. They are ordered here by the size
    // of the space they are named for.
    static const struct {
        float maxReverbTime;
        AVAudioUnitReverbPreset preset;
    } kPresets[] = {
        { 0.4f, AVAudioUnitReverbPresetSmallRoom },
        { 0.8f, AVAudioUnitReverbPresetMediumRoom },
        { 1.4f, AVAudioUnitReverbPresetLargeRoom },
        { 2.0f, AVAudioUnitReverbPresetMediumHall },
        { 3.5f, AVAudioUnitReverbPresetLargeHall },
    };
    AVAudioUnitReverbPreset preset = AVAudioUnitReverbPresetCathedral;
    for (const auto &candidate : kPresets) {
        if (_room.reverbTime <= candidate.maxReverbTime) {
            preset = candidate.preset;
            break;
        }
    }
    [reverb loadFactoryReverbPreset:preset];
}

#pragma mark - Offline Rendering

bool VROSoundGraph::enableManualRendering(double sampleRate, uint32_t maximumFrameCount) {
    if (_engine || _shutdown) {
        return false;
    }
    _manualSampleRate = sampleRate;
    _manualFrameCount = maximumFrameCount;
    std::string error;
    if (!prepare(&error) || !start(&error)) {
        pwarn("%s", error.c_str());
        return false;
    }
    return true;
}

bool VROSoundGraph::renderManually(size_t frameCount, std::vector<float> *left, std::vector<float> *right) {
    if (!isManual() || !_environment) {
        return false;
    }
    AVAudioPCMBuffer *buffer = [[[AVAudioPCMBuffer alloc]
                                 initWithPCMFormat:[_engine manualRenderingFormat]
                                     frameCapacity:_manualFrameCount] autorelease];
    while (frameCount > 0) {
        NSError *error = nil;
        const AVAudioFrameCount count = (AVAudioFrameCount) std::min<size_t>(frameCount, _manualFrameCount);
        const AVAudioEngineManualRenderingStatus status = [_engine renderOffline:count toBuffer:buffer error:&error];
        if (status != AVAudioEngineManualRenderingStatusSuccess || buffer.frameLength == 0) {
            pwarn("Offline rendering failed [status %d]: %s", (int) status, VROErrorString(error).c_str());
            return false;
        }
        float *const *channels = buffer.floatChannelData;
        left->insert(left->end(), channels[0], channels[0] + buffer.frameLength);
        right->insert(right->end(), channels[1], channels[1] + buffer.frameLength);
        frameCount -= buffer.frameLength;
    }
    return true;
}
