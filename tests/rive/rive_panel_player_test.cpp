// Host test for VRORivePanelPlayer, the file/content/draw logic that the
// Android (GLES) and Apple (Metal) Rive producers share. Runs the real rive
// core with NoOpFactory and a renderer that records its calls.
// Run by scripts/test-rive-panel-content.sh under AddressSanitizer.

#include "VRORivePanelPlayer.h"

#include "utils/no_op_factory.hpp"
#include "utils/no_op_renderer.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

int gFailures = 0;
int gChecks = 0;

void expect(bool condition, const char *what) {
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

class RecordingRenderer : public rive::NoOpRenderer {
public:
    void save() override { calls += 's'; }
    void restore() override { calls += 'r'; }
    void transform(const rive::Mat2D &matrix) override {
        if (calls.find('t') == std::string::npos) first = matrix;
        calls += 't';
    }
    void drawPath(rive::RenderPath *, rive::RenderPaint *) override { calls += 'd'; }
    void clipPath(rive::RenderPath *) override { calls += 'c'; }

    std::string calls;
    rive::Mat2D first;
};

std::string draw(VRORivePanelPlayer &player, rive::Factory *factory, float radius,
                 uint32_t background, rive::Mat2D *first = nullptr) {
    RecordingRenderer renderer;
    VRORiveAffine artboardToPanel =
        VRORiveComputeAlignment(VRORivePanelFit::Contain, 0.0f, 0.0f, 256.0f, 256.0f,
                                player.artboardBounds());
    player.draw(factory, &renderer, 256, 256, artboardToPanel, radius, background);
    if (first != nullptr) *first = renderer.first;
    return renderer.calls;
}

void testDraw(rive::Factory *factory, const std::vector<uint8_t> &bytes) {
    VRORivePanelPlayer player;
    std::string error;
    expect(draw(player, factory, 0.0f, 0u) == "sr", "an empty player draws nothing");
    expect(player.load(factory, bytes.data(), bytes.size(), "", "", &error), "file loads");
    expect(player.hasFile() && player.hasArtboard(), "default artboard instantiated");

    rive::Mat2D first;
    const std::string plain = draw(player, factory, 0.0f, 0u, &first);
    expect(plain.size() > 3 && plain.compare(0, 2, "st") == 0 && plain.back() == 'r',
           "artboard is drawn inside one save/restore, alignment first");
    expect(first.xx() == 4.0f && first.yy() == 4.0f && first.tx() == 0.0f && first.ty() == 0.0f,
           "64x64 artboard scaled to 256x256");
    expect(plain.find('d') != std::string::npos, "the square is drawn");
    expect(draw(player, factory, 16.0f, 0u).compare(0, 3, "sct") == 0,
           "a corner radius clips before the artboard");
    expect(draw(player, factory, 0.0f, 0xFF112233u).compare(0, 3, "sdt") == 0,
           "an opaque background is drawn before the artboard");
}

void testFailedLoadKeepsContent(rive::Factory *factory, const std::vector<uint8_t> &bytes) {
    VRORivePanelPlayer player;
    std::string error;
    expect(player.load(factory, bytes.data(), bytes.size(), "Second", "", &error),
           "named artboard loads");
    expect(player.artboardBounds().width() == 32.0f, "named artboard is the one shown");
    const uint8_t garbage[] = {'n', 'o', 't', ' ', 'r', 'i', 'v'};
    expect(!player.load(factory, garbage, sizeof(garbage), "", "", &error), "garbage is refused");
    expect(!error.empty(), "refusal is reported");
    expect(player.artboardBounds().width() == 32.0f, "refused load keeps the previous content");
}

void testViewModel(rive::Factory *factory, const std::vector<uint8_t> &bytes) {
    VRORivePanelPlayer player;
    std::string error;
    expect(!player.setNumber("level", 1.0f, &error) && !error.empty(),
           "a write before any file is refused");
    expect(player.load(factory, bytes.data(), bytes.size(), "", "", &error), "file loads");
    expect(player.setNumber("level", 1.0f, &error), "bound number is written");
    expect(!player.setNumber("nope", 1.0f, &error), "unknown number is refused");
    expect(!player.setBoolean("level", true, &error), "a number is not a boolean");
    expect(!player.setString("level", "x", &error), "a number is not a string");
    expect(!player.fireTrigger("level", &error), "a number is not a trigger");
}

// The fixture's animations loop, so they never settle. loopValue is property
// 59 (0x3B); rewriting its value 1 (loop) to 0 (oneShot) gives one that does.
// tests/metal/rive_content_test.mm uses the same edit.
void testSettles(rive::Factory *factory, std::vector<uint8_t> bytes) {
    VRORivePanelPlayer player;
    std::string error;
    expect(player.load(factory, bytes.data(), bytes.size(), "", "", &error), "file loads");
    bool more = true;
    for (int i = 0; i < 40; ++i) more = player.advance(0.1f);
    expect(more, "the looping fixture never settles");

    int patched = 0;
    for (size_t i = 0; i + 1 < bytes.size(); ++i) {
        if (bytes[i] == 0x3B && bytes[i + 1] == 0x01) {
            bytes[i + 1] = 0x00;
            ++patched;
        }
    }
    expect(patched == 2, "the fixture has one loopValue per animation");
    expect(player.load(factory, bytes.data(), bytes.size(), "", "", &error),
           "one-shot fixture loads");
    expect(player.advance(0.0f), "the one-shot animation starts out running");
    more = true;
    int frames = 0;
    while (more && frames < 40) {
        more = player.advance(0.1f);
        ++frames;
    }
    expect(!more, "the one-shot fixture settles");
    expect(frames >= 10, "it settles only after its one second animation");
    expect(player.setNumber("level", 1.0f, &error), "write after settling");
    // Producers advance by 0 on the first frame after a settled one, then by
    // real time.
    player.advance(0.0f);
    frames = 0;
    while (player.advance(1.0f / 60.0f) && frames < 5) ++frames;
    expect(frames < 5, "content settles again after a write");
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s panel-content.riv\n", argv[0]);
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    rive::NoOpFactory factory;
    testDraw(&factory, bytes);
    testFailedLoadKeepsContent(&factory, bytes);
    testViewModel(&factory, bytes);
    testSettles(&factory, bytes);
    if (gFailures != 0) {
        std::fprintf(stderr, "rive panel player: %d of %d checks failed\n", gFailures, gChecks);
        return 1;
    }
    std::printf("rive panel player: %d checks passed\n", gChecks);
    return 0;
}
