#include "VROOpenXRLogitechStylusBindings.h"
#include <cassert>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>

int main() {
    auto action = [](uintptr_t value) { return reinterpret_cast<XrAction>(value); };
    VROOpenXRLogitechStylusActions actions{};
    for (int i = 0; i < 2; ++i) {
        actions.aim[i] = action(1 + i);
        actions.grip[i] = action(3 + i);
        actions.tipPose[i] = action(5 + i);
        actions.tipForce[i] = action(7 + i);
        actions.middleForce[i] = action(9 + i);
        actions.frontClick[i] = action(11 + i);
        actions.frontDoubleTap[i] = action(13 + i);
        actions.backClick[i] = action(15 + i);
        actions.backDoubleTap[i] = action(17 + i);
        actions.systemClick[i] = action(19 + i);
        actions.docked[i] = action(21 + i);
        actions.haptic[i] = action(23 + i);
        actions.trigger[i] = action(25 + i);
    }

    std::map<XrPath, std::string> paths;
    auto makePath = [&](const char *path) {
        const XrPath id = static_cast<XrPath>(paths.size() + 1);
        paths.emplace(id, path);
        return id;
    };

    assert(VROOpenXRLogitechStylusBindings(false, actions, makePath).empty());
    assert(paths.empty());

    const auto bindings = VROOpenXRLogitechStylusBindings(true, actions, makePath);
    assert(bindings.size() == 26);
    std::set<std::pair<std::string, XrAction>> actual;
    for (const auto &binding : bindings) {
        assert(binding.action != XR_NULL_HANDLE);
        assert(binding.binding != XR_NULL_PATH);
        actual.insert({paths.at(binding.binding), binding.action});
    }

    assert(actual.size() == 26);
    const char *hands[] = {"/user/hand/left", "/user/hand/right"};
    for (int i = 0; i < 2; ++i) {
        const std::string hand = hands[i];
        assert(actual.count({hand + "/input/tip_logitech/force", actions.tipForce[i]}) == 1);
        assert(actual.count({hand + "/input/cluster_middle_logitech/force", actions.middleForce[i]}) == 1);
        assert(actual.count({hand + "/input/cluster_middle_logitech/force", actions.trigger[i]}) == 1);
        assert(actual.count({hand + "/input/cluster_front_logitech/click", actions.frontClick[i]}) == 1);
        assert(actual.count({hand + "/input/cluster_back_logitech/click", actions.backClick[i]}) == 1);
        assert(actual.count({hand + "/input/tip_logitech/pose", actions.tipPose[i]}) == 1);
        assert(actual.count({hand + "/output/haptic", actions.haptic[i]}) == 1);
    }

    VROOpenXRLogitechStylusActions partial = actions;
    partial.tipPose[0] = XR_NULL_HANDLE;
    partial.backDoubleTap[1] = XR_NULL_HANDLE;
    const auto reduced = VROOpenXRLogitechStylusBindings(true, partial, makePath);
    assert(reduced.size() == 24);
    return 0;
}
