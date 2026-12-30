//
//  VROSoundGraphApple.h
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

#ifndef VROSoundGraphApple_h
#define VROSoundGraphApple_h

#import <AVFoundation/AVFoundation.h>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "VROSoundRoom.h"
#include "VROSoundVoice.h"

class VROSoundEndSignal;

/*
 One playing sound. Touched only on the graph's queue.
 */
struct VROSoundSource {
    VROSoundType type;
    std::function<void()> onFinish;
    std::function<void(std::string)> onError;

    // Set once its clip has been decoded.
    std::shared_ptr<VROSoundVoice> voice;
    // Set, and retained, while it is in the engine.
    AVAudioSourceNode *node = nil;
    // As node, for a SoundField. An environment node plays ambisonics without direction once a
    // source has been removed from it while the engine runs, so each sound field has its own.
    AVAudioEnvironmentNode *environment = nil;

    bool playing = false;
    bool loop = false;
    bool muted = false;
    float volume = 1;
    float seekSeconds = -1;
    VROVector3f position;
    VROQuaternion rotation;
    VROSoundRolloffModel rolloffModel = VROSoundRolloffModel::None;
    float minDistance = 0;
    float maxDistance = 0;
};

/*
 Owns the AVAudioEngine and its nodes. Except where noted, every method runs on _queue.
 Blocks on the queue hold the graph, never the VROSoundEngineApple, so the engine can be
 destroyed on any thread.
 */
class VROSoundGraph : public std::enable_shared_from_this<VROSoundGraph> {

public:

    typedef std::function<void(VROSoundGraph &)> Task;

    VROSoundGraph();
    ~VROSoundGraph();

    // Any thread. sync must not be called from the queue.
    void async(Task task);
    void sync(const Task &task);

    void waitUntilIdle();

    // Any thread. The clip is null if it failed to decode. If keep is set it stays
    // decoded for the life of the graph.
    void decode(std::string file, bool keep,
                std::function<void(VROSoundGraph &, std::shared_ptr<const VROSoundClip>, std::string)> onDecoded);

    void setClip(std::shared_ptr<VROSoundSource> source, std::shared_ptr<const VROSoundClip> clip,
                 std::string *error);
    void play(std::shared_ptr<VROSoundSource> source);
    void pause(std::shared_ptr<VROSoundSource> source);
    void remove(std::shared_ptr<VROSoundSource> source);
    void playOneShot(const std::string &file, std::shared_ptr<VROSoundSource> source);

    void applySeek(VROSoundSource &source);
    void applyGainAndPosition(VROSoundSource &source);
    void setListener(VROVector3f position, VROVector3f forward, VROVector3f up);
    void setRoom(VROSoundRoom room);
    void setSuspended(bool suspended);
    void shutdown();

    // See VROSoundEngineApple. On the queue, through sync.
    bool enableManualRendering(double sampleRate, uint32_t maximumFrameCount);
    bool renderManually(size_t frameCount, std::vector<float> *left, std::vector<float> *right);

private:

    dispatch_queue_t _queue;
    dispatch_queue_t _decodeQueue;
    std::shared_ptr<VROSoundEndSignal> _endSignal;

    AVAudioEngine *_engine = nil;
    // For Spatial sources.
    AVAudioEnvironmentNode *_environment = nil;
    NSMutableArray *_observers = nil;

    // The sources that have a node in the engine.
    std::vector<std::shared_ptr<VROSoundSource>> _sources;
    std::map<std::string, std::deque<std::shared_ptr<VROSoundSource>>> _oneShots;

    VROVector3f _listenerPosition;
    VROVector3f _listenerForward = { 0, 0, -1 };
    VROVector3f _listenerUp = { 0, 1, 0 };
    float _reverbBlend = 0;
    VROSoundRoom _room = { 0, 0 };
    bool _suspended = false;
    bool _shutdown = false;
    bool _outputConnected = false;
    double _manualSampleRate = 0;
    uint32_t _manualFrameCount = 0;

    // Decoded files. _decodeQueue only.
    std::map<std::string, std::weak_ptr<const VROSoundClip>> _clips;
    std::map<std::string, std::shared_ptr<const VROSoundClip>> _keptClips;

    bool isManual() const { return _manualSampleRate > 0; }
    AVAudioEnvironmentNode *newEnvironment();
    void connectToMixer(AVAudioEnvironmentNode *environment);
    void orient(AVAudioEnvironmentNode *environment);
    bool prepare(std::string *error);
    bool start(std::string *error);
    bool connectOutput(std::string *error);
    bool attach(std::shared_ptr<VROSoundSource> source, std::string *error);
    void detach(VROSoundSource &source);
    void observeInterruptions();
    void outputChanged();
    void sourcesEnded();
    void applyRoom();
};

#endif /* VROSoundGraphApple_h */
