// Host test for VROSoundVoice and VROSoundRoom, the parts of the Metal driver's sound
// that use no Apple framework. Built by scripts/test-sound-voice.sh.

#include "VROSoundRoom.h"
#include "VROSoundVoice.h"
#include <cmath>
#include <cstdio>

static int gFailures = 0;

static void expect(bool condition, const char *what) {
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

static bool isNear(float a, float b) {
    return std::fabs(a - b) < 1e-4f;
}

struct Buffer {
    std::vector<float> channels[4];
    float *pointers[4];

    explicit Buffer(size_t frames) {
        for (int c = 0; c < 4; c++) {
            channels[c].assign(frames, -9);
            pointers[c] = channels[c].data();
        }
    }
};

static std::shared_ptr<VROSoundClip> makeClip(std::vector<std::vector<float>> channels) {
    std::shared_ptr<VROSoundClip> clip = std::make_shared<VROSoundClip>();
    clip->channels = channels;
    return clip;
}

static void testRolloff() {
    const VROSoundRolloffModel linear = VROSoundRolloffModel::Linear;
    const VROSoundRolloffModel logarithmic = VROSoundRolloffModel::Logarithmic;
    expect(VROSoundRolloffGain(VROSoundRolloffModel::None, 1000, 0, 1) == 1, "none never attenuates");
    expect(isNear(VROSoundRolloffGain(linear, 2, 1, 21), 0.95f), "linear near");
    expect(isNear(VROSoundRolloffGain(linear, 11, 1, 21), 0.5f), "linear half way");
    expect(VROSoundRolloffGain(linear, 21, 1, 21) == 0, "linear at the maximum");
    expect(VROSoundRolloffGain(linear, 22, 1, 21) == 0, "linear beyond the maximum");
    expect(VROSoundRolloffGain(linear, 0.5f, 0, 21) == 1, "no attenuation within a metre");
    expect(isNear(VROSoundRolloffGain(logarithmic, 2, 1, 21), 0.475f), "logarithmic near");
    expect(isNear(VROSoundRolloffGain(logarithmic, 11, 1, 21), 0.045455f), "logarithmic far");
    expect(isNear(VROSoundRolloffGain(logarithmic, 21, 1, 21), 0), "logarithmic at the maximum");
}

static void testPlayback() {
    int ends = 0;
    std::vector<float> ramp;
    for (int i = 0; i < 6; i++) {
        ramp.push_back(i + 1);
    }
    VROSoundVoice voice(makeClip({ ramp }), VROSoundType::Normal, [&ends] { ++ends; });
    Buffer buffer(4);
    std::vector<float> &left = buffer.channels[0];
    std::vector<float> &right = buffer.channels[1];

    expect(!voice.render(buffer.pointers, 4) && left[0] == 0 && right[3] == 0, "silent before it starts");
    voice.start();
    expect(voice.render(buffer.pointers, 4) && left[0] == 1 && left[3] == 4 && right[3] == 4,
           "starts at full gain, mono on both channels");
    expect(voice.render(buffer.pointers, 4) && left[1] == 6 && left[2] == 0 && ends == 1, "runs out");
    expect(!voice.isStopped() && voice.consumeEnd() && voice.isStopped() && !voice.consumeEnd(), "end is consumed once");
    expect(!voice.render(buffer.pointers, 4) && left[0] == 0, "silent after the end");

    voice.start();
    voice.render(buffer.pointers, 4);
    expect(left[0] == 1, "starts again from the beginning");
    voice.setLoop(true);
    voice.render(buffer.pointers, 4);
    expect(left[0] == 5 && left[1] == 6 && left[2] == 1 && left[3] == 2 && ends == 1, "loops without a gap");
    voice.seekToFrame(4);
    voice.render(buffer.pointers, 4);
    expect(left[0] == 5 && left[2] == 1, "seeks");
    voice.setLoop(false);
    voice.render(buffer.pointers, 4);
    voice.render(buffer.pointers, 4);
    expect(ends == 2, "stops looping");

    // Started again before the end was consumed: it must keep playing.
    voice.start();
    expect(voice.consumeEnd() && !voice.isStopped(), "a restart survives the end before it");

    // Seek after the end, then play: from the seek.
    voice.render(buffer.pointers, 4);
    voice.render(buffer.pointers, 4);
    voice.consumeEnd();
    voice.seekToFrame(2);
    expect(!voice.render(buffer.pointers, 4), "a seek does not play");
    voice.start();
    voice.render(buffer.pointers, 1);
    expect(voice.render(buffer.pointers, 1) && left[0] == 4, "plays from the seek");

    voice.seekToFrame(1000);
    voice.render(buffer.pointers, 4);
    expect(left[0] == 0 && voice.consumeEnd(), "a seek past the end ends it");
}

static void testGain() {
    VROSoundVoice voice(makeClip({ std::vector<float>(100, 1), std::vector<float>(100, 3) }),
                        VROSoundType::Spatial, nullptr);
    Buffer buffer(4);
    std::vector<float> &out = buffer.channels[0];
    voice.setGain(0.5f);
    voice.start();
    voice.render(buffer.pointers, 4);
    expect(isNear(out[0], 1) && isNear(out[3], 1), "a spatial voice averages its channels");
    voice.setGain(0);
    voice.render(buffer.pointers, 4);
    expect(isNear(out[0], 1) && isNear(out[2], 0.5f), "gain is ramped");
    expect(voice.render(buffer.pointers, 4) && out[0] == 0 && out[3] == 0, "then silent, and still playing");
    voice.setGain(0.5f);
    voice.render(buffer.pointers, 4);
    voice.pause();
    expect(voice.render(buffer.pointers, 4) && isNear(out[0], 1) && isNear(out[3], 0.25f), "a pause fades out");
    expect(!voice.render(buffer.pointers, 4) && out[0] == 0, "and then renders silence");
    voice.start();
    voice.render(buffer.pointers, 4);
    expect(out[0] == 0 && isNear(out[3], 0.75f), "a resume fades in");
}

static void testSoundField() {
    // A source to the left: ACN order is W, Y (left), Z (up), X (front).
    VROSoundVoice voice(makeClip({ { 1, 1, 1 }, { 1, 1, 1 }, { 0, 0, 0 }, { 0, 0, 0 } }),
                        VROSoundType::SoundField, nullptr);
    Buffer buffer(1);
    voice.start();
    voice.render(buffer.pointers, 1);
    expect(buffer.channels[0][0] == 1 && isNear(buffer.channels[1][0], 1) && isNear(buffer.channels[3][0], 0),
           "not rotated");
    // Counterclockwise by 90 degrees seen from above: left goes to the back.
    const float half = std::sqrt(0.5f);
    voice.setRotation(VROQuaternion(0, half, 0, half));
    voice.render(buffer.pointers, 1);
    expect(isNear(buffer.channels[0][0], 1) && isNear(buffer.channels[1][0], 0) &&
           isNear(buffer.channels[2][0], 0) && isNear(buffer.channels[3][0], -1), "rotated about +Y");
    // About the viewing direction -Z, clockwise by 90 degrees: left goes up.
    voice.setRotation(VROQuaternion(0, 0, -half, half));
    voice.render(buffer.pointers, 1);
    expect(isNear(buffer.channels[2][0], 1) && isNear(buffer.channels[1][0], 0), "rotated about -Z");

    expect(!VROSoundVoice::supportsChannelCount(VROSoundType::SoundField, 2), "a sound field needs 4 channels");
    expect(!VROSoundVoice::supportsChannelCount(VROSoundType::Normal, 6), "surround is not stereo");
}

static void testRoom() {
    const VROSoundRoom marble = VROSoundRoom::estimate(10, 5, 10, "marble", "MARBLE", "marble");
    const VROSoundRoom curtains = VROSoundRoom::estimate(10, 5, 10, "curtain_heavy", "curtain_heavy", "curtain_heavy");
    const VROSoundRoom small = VROSoundRoom::estimate(2, 2, 2, "marble", "marble", "marble");
    const VROSoundRoom open = VROSoundRoom::estimate(10, 5, 10, "transparent", "no such material", "");
    expect(marble.reverbTime > 5 && marble.reflectance > 0.98f, "marble rings");
    expect(curtains.reverbTime < 0.3f && curtains.reflectance < 0.4f, "curtains do not");
    expect(small.reverbTime < marble.reverbTime, "a small room is shorter");
    expect(open.reflectance == 0 && open.reverbTime < 0.1f, "transparent and unknown materials reflect nothing");
    expect(VROSoundRoom::estimate(0, 0, 0, "marble", "marble", "marble").reflectance == 0, "no size, no room");
}

int main() {
    testRolloff();
    testPlayback();
    testGain();
    testSoundField();
    testRoom();
    if (gFailures == 0) {
        std::printf("sound voice tests passed\n");
    }
    return gFailures == 0 ? 0 : 1;
}
