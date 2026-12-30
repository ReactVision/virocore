//
//  VRORivePanelPlayer.h
//  ViroRenderer
//
//  The GPU-neutral half of a Rive producer: the File, its instantiated content
//  (VRORivePanelContent), view-model writes, pointer events, the advance, and
//  drawing one frame through a rive::Renderer. Shared by VRORivePanelScene
//  (GLES, Android) and VRORiveMetalScene (Metal, Apple). Includes rive headers,
//  so only rive-flagged sources and the host tests include it.
//
//  The factory passed to load() and draw() is the render context the content
//  is drawn with. It must be the same one for the player's lifetime and must
//  outlive it: paths, paints and fonts are objects of that context.
//

#pragma once

#include "VRORivePanelContent.h"
#include "VRORivePanelGeometry.h"

#include "rive/factory.hpp"
#include "rive/renderer.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

class __attribute__((visibility("hidden"))) VRORivePanelPlayer {
public:
    // Imports the file and instantiates the named artboard and state machine
    // (empty = default). On failure the previous content is kept.
    bool load(rive::Factory *factory, const uint8_t *bytes, size_t length,
              const std::string &artboard, const std::string &stateMachine, std::string *error);
    // Re-instantiates on the current file. A state machine that the new
    // artboard lacks falls back to the default and reports it in *error
    // while still returning true.
    bool selectArtboard(const std::string &artboard, const std::string &stateMachine,
                        std::string *error);
    bool selectStateMachine(const std::string &stateMachine, std::string *error);

    bool hasFile() const { return _file != nullptr; }
    bool hasArtboard() const { return _content.artboard != nullptr; }
    VRORiveRect artboardBounds() const;

    bool setNumber(const std::string &path, float value, std::string *error);
    bool setBoolean(const std::string &path, bool value, std::string *error);
    bool setString(const std::string &path, const std::string &value, std::string *error);
    bool fireTrigger(const std::string &path, std::string *error);

    // Artboard-space position, already routed (see VRORivePointerRouter).
    void pointer(VRORivePointerAction action, float artboardX, float artboardY, int pointerId);

    // Advances the state machine (or the artboard when the file has none).
    // Returns true while more frames are needed.
    bool advance(float elapsedSeconds);

    // Draws the background and the artboard, clipped to the panel's rounded
    // rect when cornerRadiusPx > 0. The caller owns the frame around it.
    void draw(rive::Factory *factory, rive::Renderer *renderer, int widthPx, int heightPx,
              const VRORiveAffine &artboardToPanel, float cornerRadiusPx,
              uint32_t backgroundColor);

private:
    rive::rcp<rive::File> _file;
    // Reset before _file is replaced: instances point into the file they came from.
    VRORivePanelContent _content;

    rive::rcp<rive::RenderPath> _shapePath;
    float _shapeWidth = 0.0f, _shapeHeight = 0.0f, _shapeRadius = -1.0f;
    rive::rcp<rive::RenderPaint> _backgroundPaint;
};
