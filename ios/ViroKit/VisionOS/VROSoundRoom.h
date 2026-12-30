//
//  VROSoundRoom.h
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

#ifndef VROSoundRoom_h
#define VROSoundRoom_h

#include <string>

/*
 What setSoundRoom's box and materials say about its reverberation.
 */
struct VROSoundRoom {
    // Seconds for the sound to decay by 60 dB, at 1 kHz.
    float reverbTime;
    // The part of the sound its surfaces give back, from 0 (all of it is absorbed) to 1.
    float reflectance;

    /*
     Estimate them from the room's size in metres and its material names, which are the
     ones the iOS and Android drivers take ("marble", "curtain_heavy", ...). An unknown
     name is transparent, as it is there. The absorption of each material and Eyring's
     formula are those of Resonance Audio's room_effects_utils.cc.
     */
    static VROSoundRoom estimate(float sizeX, float sizeY, float sizeZ,
                                 const std::string &wallMaterial,
                                 const std::string &ceilingMaterial,
                                 const std::string &floorMaterial);
};

#endif /* VROSoundRoom_h */
