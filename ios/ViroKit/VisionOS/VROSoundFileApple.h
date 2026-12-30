//
//  VROSoundFileApple.h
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

#ifndef VROSoundFileApple_h
#define VROSoundFileApple_h

#include <memory>
#include <string>
#include "VROSoundVoice.h"

/*
 Decode a whole sound file, given as a path, a file:// URL or the name of a resource in
 the main bundle, at the given sample rate. Takes the formats AudioToolbox reads (WAV,
 AIFF, CAF, MP3, AAC, ...), which do not include Ogg Vorbis. Returns null, and sets the
 error, if the file cannot be opened or has no audio.
 */
std::shared_ptr<const VROSoundClip> VRODecodeSoundFile(const std::string &file, double sampleRate,
                                                       std::string *error);

#endif /* VROSoundFileApple_h */
