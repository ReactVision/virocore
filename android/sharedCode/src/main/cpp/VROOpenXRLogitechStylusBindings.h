#pragma once

#include <openxr/openxr.h>
#include <string>
#include <vector>

static constexpr const char *kVROOpenXRLogitechStylusProfile =
    "/interaction_profiles/logitech/mx_ink_stylus_logitech";

struct VROOpenXRLogitechStylusActions {
    XrAction aim[2];
    XrAction grip[2];
    XrAction trigger[2];
    XrAction tipPose[2];
    XrAction tipForce[2];
    XrAction middleForce[2];
    XrAction frontClick[2];
    XrAction frontDoubleTap[2];
    XrAction backClick[2];
    XrAction backDoubleTap[2];
    XrAction systemClick[2];
    XrAction docked[2];
    XrAction haptic[2];
};

template <typename MakePath>
inline std::vector<XrActionSuggestedBinding> VROOpenXRLogitechStylusBindings(
        bool extensionEnabled, const VROOpenXRLogitechStylusActions &actions,
        MakePath makePath) {
    std::vector<XrActionSuggestedBinding> bindings;
    if (!extensionEnabled) return bindings;

    const char *hands[] = {"/user/hand/left", "/user/hand/right"};
    auto add = [&](XrAction action, const std::string &path) {
        if (action == XR_NULL_HANDLE) return;
        const XrPath resolved = makePath(path.c_str());
        if (resolved != XR_NULL_PATH) bindings.push_back({action, resolved});
    };

    for (int i = 0; i < 2; ++i) {
        const std::string hand = hands[i];
        add(actions.aim[i], hand + "/input/aim/pose");
        add(actions.grip[i], hand + "/input/grip/pose");
        // The profile replaces Meta's emulation of a Touch controller, where the
        // middle button was the trigger, so the pen's hand keeps its clicks.
        add(actions.trigger[i], hand + "/input/cluster_middle_logitech/force");
        add(actions.tipPose[i], hand + "/input/tip_logitech/pose");
        add(actions.tipForce[i], hand + "/input/tip_logitech/force");
        add(actions.middleForce[i], hand + "/input/cluster_middle_logitech/force");
        add(actions.frontClick[i], hand + "/input/cluster_front_logitech/click");
        add(actions.frontDoubleTap[i], hand + "/input/cluster_front_logitech/double_tap_logitech");
        add(actions.backClick[i], hand + "/input/cluster_back_logitech/click");
        add(actions.backDoubleTap[i], hand + "/input/cluster_back_logitech/double_tap_logitech");
        add(actions.systemClick[i], hand + "/input/system/click");
        add(actions.docked[i], hand + "/input/dock_logitech/docked_logitech");
        add(actions.haptic[i], hand + "/output/haptic");
    }
    return bindings;
}
