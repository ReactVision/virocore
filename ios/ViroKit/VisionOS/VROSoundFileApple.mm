//
//  VROSoundFileApple.mm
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

#include "VROSoundFileApple.h"
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <cstddef>
#include <vector>
#include "VROStringUtil.h"

static NSURL *VROSoundFileURL(const std::string &file) {
    NSString *string = [NSString stringWithUTF8String:file.c_str()];
    if (string.length == 0) {
        return nil;
    }
    if (VROStringUtil::startsWith(file, "file:")) {
        return [NSURL URLWithString:string];
    }
    if (![string isAbsolutePath]) {
        NSURL *bundled = [[NSBundle mainBundle] URLForResource:string withExtension:nil];
        if (bundled) {
            return bundled;
        }
    }
    return [NSURL fileURLWithPath:string];
}

std::shared_ptr<const VROSoundClip> VRODecodeSoundFile(const std::string &file, double sampleRate,
                                                       std::string *error) {
    NSURL *url = VROSoundFileURL(file);
    ExtAudioFileRef audioFile = nullptr;
    OSStatus status = url ? ExtAudioFileOpenURL((CFURLRef) url, &audioFile) : kAudio_ParamError;
    if (status != noErr) {
        *error = "Failed to open sound file [" + file + "], status " + std::to_string((int) status);
        return nullptr;
    }

    AudioStreamBasicDescription format = {};
    UInt32 size = sizeof(format);
    status = ExtAudioFileGetProperty(audioFile, kExtAudioFileProperty_FileDataFormat, &size, &format);
    const UInt32 channelCount = format.mChannelsPerFrame;
    if (status == noErr) {
        format = {};
        format.mSampleRate = sampleRate;
        format.mFormatID = kAudioFormatLinearPCM;
        format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved;
        format.mBytesPerPacket = sizeof(float);
        format.mFramesPerPacket = 1;
        format.mBytesPerFrame = sizeof(float);
        format.mChannelsPerFrame = channelCount;
        format.mBitsPerChannel = 8 * sizeof(float);
        status = ExtAudioFileSetProperty(audioFile, kExtAudioFileProperty_ClientDataFormat,
                                         sizeof(format), &format);
    }

    std::shared_ptr<VROSoundClip> clip = std::make_shared<VROSoundClip>();
    clip->channels.resize(channelCount);

    // AudioBufferList ends in an array of one buffer; a non-interleaved list needs one
    // per channel.
    std::vector<uint8_t> listStorage(offsetof(AudioBufferList, mBuffers) +
                                     std::max<size_t>(channelCount, 1) * sizeof(AudioBuffer));
    AudioBufferList *list = reinterpret_cast<AudioBufferList *>(listStorage.data());
    const UInt32 kChunkFrames = 16384;

    while (status == noErr && channelCount > 0) {
        const size_t decoded = clip->frameCount();
        list->mNumberBuffers = channelCount;
        for (UInt32 c = 0; c < channelCount; c++) {
            clip->channels[c].resize(decoded + kChunkFrames);
            list->mBuffers[c].mNumberChannels = 1;
            list->mBuffers[c].mDataByteSize = kChunkFrames * sizeof(float);
            list->mBuffers[c].mData = clip->channels[c].data() + decoded;
        }
        UInt32 frames = kChunkFrames;
        status = ExtAudioFileRead(audioFile, &frames, list);
        for (std::vector<float> &channel : clip->channels) {
            channel.resize(decoded + (status == noErr ? frames : 0));
        }
        if (frames == 0) {
            break;
        }
    }
    ExtAudioFileDispose(audioFile);

    if (status != noErr || clip->frameCount() == 0) {
        *error = "Failed to decode sound file [" + file + "], status " + std::to_string((int) status);
        return nullptr;
    }
    for (std::vector<float> &channel : clip->channels) {
        channel.shrink_to_fit();
    }
    return clip;
}
