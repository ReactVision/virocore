//
//  VRORivePanelPlayer.cpp
//  ViroRenderer
//
//  Compiled with the flags the rive archives use: viro_rive_sources() on
//  Android, ios/ViroKit/Rive/VRORiveSharedSources.mm on Apple.
//

#include "VRORivePanelPlayer.h"

#include "rive/math/circle_constant.hpp"
#include "rive/math/raw_path.hpp"
#include "rive/viewmodel/runtime/viewmodel_instance_runtime.hpp"

#include <utility>

namespace {

const char *importResultName(rive::ImportResult result) {
    switch (result) {
        case rive::ImportResult::success: return "success";
        case rive::ImportResult::unsupportedVersion: return "unsupported version";
        case rive::ImportResult::malformed: return "malformed";
    }
    return "unknown";
}

// The panel's shape in panel pixels: a rect, or a rounded rect for r > 0.
rive::rcp<rive::RenderPath> makePanelShapePath(rive::Factory *factory, float w, float h, float r) {
    rive::RawPath path;
    if (r <= 0.0f) {
        path.addRect(rive::AABB(0.0f, 0.0f, w, h));
        return factory->makeRenderPath(path, rive::FillRule::nonZero);
    }
    // Cubic quarter circles, same constant rive uses for ovals.
    const float c = r * rive::icircleConstant;
    path.moveTo(r, 0.0f);
    path.lineTo(w - r, 0.0f);
    path.cubicTo(w - c, 0.0f, w, c, w, r);
    path.lineTo(w, h - r);
    path.cubicTo(w, h - c, w - c, h, w - r, h);
    path.lineTo(r, h);
    path.cubicTo(c, h, 0.0f, h - c, 0.0f, h - r);
    path.lineTo(0.0f, r);
    path.cubicTo(0.0f, c, c, 0.0f, r, 0.0f);
    path.close();
    return factory->makeRenderPath(path, rive::FillRule::nonZero);
}

bool requireViewModel(const VRORivePanelContent &content, const std::string &path,
                      std::string *error) {
    if (content.viewModel != nullptr) return true;
    *error = content.artboard == nullptr
                 ? "view-model write to \"" + path + "\" before any artboard is loaded"
                 : "artboard \"" + content.artboard->name() + "\" has no view model; dropped \"" +
                       path + "\"";
    return false;
}

std::string missingProperty(const char *kind, const std::string &path) {
    return std::string("view model has no ") + kind + " property \"" + path + "\"";
}

} // namespace

bool VRORivePanelPlayer::load(rive::Factory *factory, const uint8_t *bytes, size_t length,
                              const std::string &artboard, const std::string &stateMachine,
                              std::string *error) {
    rive::ImportResult result = rive::ImportResult::malformed;
    rive::rcp<rive::File> file =
        rive::File::import(rive::Span<const uint8_t>(bytes, length), factory, &result);
    if (file == nullptr || result != rive::ImportResult::success) {
        *error = std::string("rive::File::import: ") + importResultName(result);
        return false;
    }
    VRORivePanelContent content;
    std::string instantiateNote;
    if (!VRORivePanelInstantiate(*file, artboard, stateMachine, &content, &instantiateNote)) {
        *error = instantiateNote;
        return false;
    }
    _content.reset();
    _file = std::move(file);
    _content = std::move(content);
    *error = instantiateNote;
    return true;
}

bool VRORivePanelPlayer::selectArtboard(const std::string &artboard,
                                        const std::string &stateMachine, std::string *error) {
    if (_file == nullptr) {
        return true; // Applied when a file loads.
    }
    VRORivePanelContent content;
    if (!VRORivePanelInstantiate(*_file, artboard, stateMachine, &content, error)) {
        return false;
    }
    _content = std::move(content);
    return true;
}

bool VRORivePanelPlayer::selectStateMachine(const std::string &stateMachine, std::string *error) {
    if (_content.artboard == nullptr) {
        return true;
    }
    std::unique_ptr<rive::StateMachineInstance> machine =
        VRORivePanelMakeStateMachine(_content.artboard.get(), stateMachine);
    if (machine == nullptr) {
        *error = stateMachine.empty()
                     ? "artboard \"" + _content.artboard->name() + "\" has no state machine"
                     : "artboard \"" + _content.artboard->name() +
                           "\" has no state machine named \"" + stateMachine + "\"";
        return false;
    }
    _content.stateMachine = std::move(machine);
    if (_content.viewModel != nullptr) {
        _content.stateMachine->bindViewModelInstance(_content.viewModel->instance());
    }
    _content.stateMachine->advanceAndApply(0.0f);
    return true;
}

VRORiveRect VRORivePanelPlayer::artboardBounds() const {
    if (_content.artboard == nullptr) return {};
    const rive::AABB bounds = _content.artboard->bounds();
    return VRORiveRect{bounds.left(), bounds.top(), bounds.right(), bounds.bottom()};
}

bool VRORivePanelPlayer::setNumber(const std::string &path, float value, std::string *error) {
    if (!requireViewModel(_content, path, error)) return false;
    rive::ViewModelInstanceNumberRuntime *property = _content.viewModel->propertyNumber(path);
    if (property == nullptr) {
        *error = missingProperty("number", path);
        return false;
    }
    property->value(value);
    return true;
}

bool VRORivePanelPlayer::setBoolean(const std::string &path, bool value, std::string *error) {
    if (!requireViewModel(_content, path, error)) return false;
    rive::ViewModelInstanceBooleanRuntime *property =
        _content.viewModel->propertyBoolean(path);
    if (property == nullptr) {
        *error = missingProperty("boolean", path);
        return false;
    }
    property->value(value);
    return true;
}

bool VRORivePanelPlayer::setString(const std::string &path, const std::string &value,
                                   std::string *error) {
    if (!requireViewModel(_content, path, error)) return false;
    rive::ViewModelInstanceStringRuntime *property = _content.viewModel->propertyString(path);
    if (property == nullptr) {
        *error = missingProperty("string", path);
        return false;
    }
    property->value(value);
    return true;
}

bool VRORivePanelPlayer::fireTrigger(const std::string &path, std::string *error) {
    if (!requireViewModel(_content, path, error)) return false;
    rive::ViewModelInstanceTriggerRuntime *property =
        _content.viewModel->propertyTrigger(path);
    if (property == nullptr) {
        *error = missingProperty("trigger", path);
        return false;
    }
    property->trigger();
    return true;
}

void VRORivePanelPlayer::pointer(VRORivePointerAction action, float artboardX, float artboardY,
                                 int pointerId) {
    rive::StateMachineInstance *machine = _content.stateMachine.get();
    if (machine == nullptr) return;
    const rive::Vec2D position(artboardX, artboardY);
    // state_machine_instance.hpp:193-203. pointerDown/Up take no timestamp at
    // this pin; pointerMove's defaults to 0.
    switch (action) {
        case VRORivePointerAction::Down: machine->pointerDown(position, pointerId); break;
        case VRORivePointerAction::Move: machine->pointerMove(position, 0.0f, pointerId); break;
        case VRORivePointerAction::Up: machine->pointerUp(position, pointerId); break;
        case VRORivePointerAction::Exit: machine->pointerExit(position, pointerId); break;
        case VRORivePointerAction::Drop: break;
    }
}

bool VRORivePanelPlayer::advance(float elapsedSeconds) {
    if (_content.stateMachine != nullptr) {
        return _content.stateMachine->advanceAndApply(elapsedSeconds);
    }
    if (_content.artboard != nullptr) {
        return _content.artboard->advance(elapsedSeconds);
    }
    return false;
}

void VRORivePanelPlayer::draw(rive::Factory *factory, rive::Renderer *renderer, int widthPx,
                              int heightPx, const VRORiveAffine &artboardToPanel,
                              float cornerRadiusPx, uint32_t backgroundColor) {
    const float w = float(widthPx);
    const float h = float(heightPx);
    const float r = VRORiveClampCornerRadius(cornerRadiusPx, w, h);
    if (_shapePath == nullptr || _shapeWidth != w || _shapeHeight != h || _shapeRadius != r) {
        _shapePath = makePanelShapePath(factory, w, h, r);
        _shapeWidth = w;
        _shapeHeight = h;
        _shapeRadius = r;
    }

    renderer->save();
    if (r > 0.0f) {
        // Anti-aliased in Rive's coverage-based clip modes; in MSAA mode
        // the clip is antialiased by the samples.
        renderer->clipPath(_shapePath.get());
    }
    if ((backgroundColor >> 24) != 0) {
        if (_backgroundPaint == nullptr) {
            _backgroundPaint = factory->makeRenderPaint();
            _backgroundPaint->style(rive::RenderPaintStyle::fill);
        }
        _backgroundPaint->color(backgroundColor);
        renderer->drawPath(_shapePath.get(), _backgroundPaint.get());
    }
    if (_content.artboard != nullptr) {
        renderer->transform(rive::Mat2D(artboardToPanel.xx, artboardToPanel.xy,
                                        artboardToPanel.yx, artboardToPanel.yy,
                                        artboardToPanel.tx, artboardToPanel.ty));
        _content.artboard->draw(renderer);
    }
    renderer->restore();
}
