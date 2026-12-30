//
//  VROSoundRoom.cpp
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

#include "VROSoundRoom.h"
#include <algorithm>
#include <cmath>
#include <strings.h>

// Mean absorption over the 500 Hz, 1 kHz and 2 kHz octave bands.
static const struct {
    const char *name;
    float absorption;
} kMaterials[] = {
    { "transparent", 1.0f },
    { "acoustic_ceiling_tiles", 0.84f },
    { "brick_bare", 0.04f },
    { "brick_painted", 0.02f },
    { "concrete_block_coarse", 0.33f },
    { "concrete_block_painted", 0.073f },
    { "curtain_heavy", 0.657f },
    { "fiber_glass_insulation", 0.99f },
    { "glass_thin", 0.03f },
    { "glass_thick", 0.123f },
    { "grass", 0.517f },
    { "linoleum_on_concrete", 0.03f },
    { "marble", 0.013f },
    { "metal", 0.05f },
    { "parquet_on_concrete", 0.063f },
    { "plaster_rough", 0.043f },
    { "plaster_smooth", 0.03f },
    { "plywood_panel", 0.12f },
    { "polished_concrete_or_tile", 0.018f },
    { "sheet_rock", 0.053f },
    { "water_or_ice_surface", 0.016f },
    { "wood_ceiling", 0.077f },
    { "wood_panel", 0.12f },
};

static float getAbsorption(const std::string &material) {
    for (const auto &candidate : kMaterials) {
        if (strcasecmp(material.c_str(), candidate.name) == 0) {
            return candidate.absorption;
        }
    }
    return 1.0f;
}

VROSoundRoom VROSoundRoom::estimate(float sizeX, float sizeY, float sizeZ,
                                    const std::string &wallMaterial,
                                    const std::string &ceilingMaterial,
                                    const std::string &floorMaterial) {
    VROSoundRoom room = { 0, 0 };
    const float volume = sizeX * sizeY * sizeZ;
    if (!(sizeX > 0 && sizeY > 0 && sizeZ > 0)) {
        return room;
    }
    const float wallArea = 2 * sizeY * (sizeX + sizeZ);
    const float floorArea = sizeX * sizeZ;
    const float totalArea = wallArea + 2 * floorArea;
    const float absorption = (wallArea * getAbsorption(wallMaterial) +
                              floorArea * getAbsorption(ceilingMaterial) +
                              floorArea * getAbsorption(floorMaterial)) / totalArea;

    static const float kEyring = 0.161f;
    static const float kAirAbsorption = 0.0015f;
    room.reflectance = std::max(0.0f, 1.0f - absorption);
    room.reverbTime = kEyring * volume /
        (-totalArea * std::log(std::max(room.reflectance, 1e-4f)) + 4 * kAirAbsorption * volume);
    return room;
}
