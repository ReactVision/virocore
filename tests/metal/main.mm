// Runs the tests of the Metal renderer. Exits with 1 if any check fails.

#import <Metal/Metal.h>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include "VRODriverVisionOS.h"
#include "VROPlatformUtil.h"

int runRenderTests(std::shared_ptr<VRODriverVisionOS> driver, const std::vector<std::string> &filters);
int runSoundTests(std::shared_ptr<VRODriverVisionOS> driver);
int runRiveContentTests(std::shared_ptr<VRODriverVisionOS> driver);

static bool selected(const std::string &name, const std::vector<std::string> &filters) {
    for (const std::string &filter : filters) {
        if (name.find(filter) != std::string::npos) {
            return true;
        }
    }
    return filters.empty();
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const std::vector<std::string> filters(argv + 1, argv + argc);
        id <MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "No Metal device\n");
            return 1;
        }
        std::printf("Metal device: %s\n", device.name.UTF8String);
        setvbuf(stdout, nullptr, _IONBF, 0);

        // The tests own the render loop, so renderer tasks wait until they drain them.
        VROPlatformSetUseDirectRendererQueue(true);
        int failures = 0;
        if (selected("sound", filters)) {
            failures += runSoundTests(std::make_shared<VRODriverVisionOS>(device));
        }
#if VIRO_WITH_RIVE
        if (selected("rive", filters)) {
            failures += runRiveContentTests(std::make_shared<VRODriverVisionOS>(device));
        }
#endif
        failures += runRenderTests(std::make_shared<VRODriverVisionOS>(device), filters);
        std::printf(failures == 0 ? "All tests passed\n" : "%d checks FAILED\n", failures);
        return failures == 0 ? 0 : 1;
    }
}
