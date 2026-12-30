// Tests of the Metal driver's sound (VROSoundEngineApple, VROSoundApple and the players).
//
// The sound engine renders offline, so no audio device is needed, and the assertions are
// on the samples it produces. Only the last test uses the output device, if there is one. runSoundTests() returns the number of failures. It must run
// on the main thread, with a driver that has not played anything yet, and it leaves that
// driver's sound engine in manual rendering mode.

#import <AVFoundation/AVFoundation.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "VROAudioPlayeriOS.h"
#include "VROAudioPlayerStreamiOS.h"
#include "VROCamera.h"
#include "VRODriverVisionOS.h"
#include "VROPlatformUtil.h"
#include "VRORenderContext.h"
#include "VROSoundApple.h"
#include "VROSoundDataGVR.h"
#include "VROSoundEngineApple.h"

namespace {

const int kSampleRate = 48000;
const float kAmplitude = 0.25f;
// High enough for the head to shadow the far ear.
const float kFrequency = 3000;

int gFailures = 0;

void expect(bool condition, const char *what, double value = 0, double other = 0) {
    printf("%s: %s [%f, %f]\n", condition ? "  ok" : "FAIL", what, value, other);
    if (!condition) {
        ++gFailures;
    }
}

class TestDelegate : public VROSoundDelegateInternal {
public:
    int ready = 0;
    int failed = 0;
    int finished = 0;
    std::string error;

    void soundIsReady() override { ++ready; }
    void soundDidFail(std::string message) override { ++failed; error = message; }
    void soundDidFinish() override { ++finished; }
};

// Data whose load finishes when the test says so.
class DeferredSoundData : public VROSoundData {
public:
    std::string path;

    std::string getLocalFilePath() override { return path; }
    void finish(std::string loadedPath) {
        path = loadedPath;
        std::shared_ptr<VROSoundDataDelegate> delegate = _delegate.lock();
        if (delegate) {
            delegate->dataIsReady();
        }
    }
};

typedef std::vector<std::vector<float>> Channels;

std::vector<float> tone(float seconds, float amplitude) {
    std::vector<float> samples((size_t) (seconds * kSampleRate));
    for (size_t i = 0; i < samples.size(); i++) {
        samples[i] = amplitude * sinf(2 * M_PI * kFrequency * i / kSampleRate);
    }
    return samples;
}

std::string writeWav(const char *name, const Channels &channels) {
    const std::string path = std::string([NSTemporaryDirectory() UTF8String]) + "viro_sound_test_" + name;
    FILE *file = fopen(path.c_str(), "wb");
    if (!file) {
        return "";
    }
    // Apple platforms are little endian, as WAV is.
    auto write32 = [file](uint32_t value) { fwrite(&value, 4, 1, file); };
    auto write16 = [file](uint16_t value) { fwrite(&value, 2, 1, file); };
    const uint16_t channelCount = (uint16_t) channels.size();
    const uint32_t dataSize = (uint32_t) channels[0].size() * channelCount * 2;
    fwrite("RIFF", 1, 4, file);
    write32(36 + dataSize);
    fwrite("WAVEfmt ", 1, 8, file);
    write32(16);
    write16(1);  // PCM
    write16(channelCount);
    write32(kSampleRate);
    write32(kSampleRate * channelCount * 2);
    write16(channelCount * 2);
    write16(16);
    fwrite("data", 1, 4, file);
    write32(dataSize);
    for (size_t i = 0; i < channels[0].size(); i++) {
        for (const std::vector<float> &channel : channels) {
            write16((uint16_t) (int16_t) lrintf(channel[i] * 32767));
        }
    }
    fclose(file);
    return path;
}

struct Output {
    std::vector<float> left, right;

    static float rms(const std::vector<float> &samples, size_t begin, size_t end) {
        double sum = 0;
        for (size_t i = begin; i < end && i < samples.size(); i++) {
            sum += (double) samples[i] * samples[i];
        }
        return end > begin ? (float) sqrt(sum / (end - begin)) : 0;
    }
    float leftRms() const { return rms(left, 0, left.size()); }
    float rightRms() const { return rms(right, 0, right.size()); }
    float totalRms() const { return hypotf(leftRms(), rightRms()); }
};

class SoundTests {
public:
    explicit SoundTests(std::shared_ptr<VRODriverVisionOS> driver) :
        _driver(driver),
        _engine(driver->getSoundEngine()) {
        _mono = writeWav("mono.wav", { tone(0.25f, kAmplitude) });
        _leftOnly = writeWav("left.wav", { tone(0.25f, kAmplitude), std::vector<float>(kSampleRate / 4) });

        std::vector<float> late = tone(1, kAmplitude);
        std::fill(late.begin(), late.begin() + kSampleRate / 2, 0.0f);
        _late = writeWav("late.wav", { late });

        // First order ambisonics (W, Y, Z, X; SN3D) of a source to the left.
        const std::vector<float> source = tone(0.25f, kAmplitude);
        const std::vector<float> silence(source.size());
        _soundField = writeWav("field.wav", { source, source, silence, silence });

        _bad = std::string([NSTemporaryDirectory() UTF8String]) + "viro_sound_test_bad.wav";
        FILE *file = fopen(_bad.c_str(), "wb");
        if (file) {
            fputs("this is not a sound", file);
            fclose(file);
        }
    }

    void run() {
        expect(_engine->enableManualRendering(kSampleRate, 512), "sound engine renders without a device");
        if (gFailures > 0) {
            return;
        }
        testSpatialDirection();
        testRolloff();
        testVolumeAndMute();
        testLoopAndFinish();
        testPauseAndSeek();
        testStereo();
        testSoundField();
        testLoading();
        testOneShots();
        testRoom();
        testDriverPause();
        testStreaming();
        testAudioPlayer();
        testOutputDevice();
    }

private:
    std::shared_ptr<VRODriverVisionOS> _driver;
    std::shared_ptr<VROSoundEngineApple> _engine;
    std::string _mono, _leftOnly, _late, _soundField, _bad;

    Output render(float seconds) {
        Output output;
        if (!_engine->renderManually((size_t) (seconds * kSampleRate), &output.left, &output.right)) {
            expect(false, "engine renders");
        }
        return output;
    }

    // Let a change take effect: gains are ramped, and HRTF filters have a short tail.
    void settle() {
        _engine->waitUntilIdle();
        render(0.1f);
    }

    // Run what was dispatched to the rendering thread until the condition holds.
    bool waitFor(std::function<bool()> condition) {
        _engine->waitUntilIdle();
        for (int i = 0; i < 1000; i++) {
#if VRO_PLATFORM_MACOS
            VROPlatformDrainRendererQueue();
#endif
            if (condition()) {
                return true;
            }
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        return false;
    }

    std::shared_ptr<VROSound> newLoop(const std::string &path, VROSoundType type) {
        std::shared_ptr<VROSound> sound = _driver->newSound(path, VROResourceType::LocalFile, type);
        sound->setLoop(true);
        sound->play();
        return sound;
    }

    void setListener(VROVector3f position, float yaw) {
        VROMatrix4f rotation;
        rotation.rotateY(yaw);
        VROCamera camera;
        camera.setPosition(position);
        camera.setHeadRotation(rotation);
        VRORenderContext context(nullptr);
        context.setCamera(camera);
        _driver->willRenderFrame(context);
    }

    void testSpatialDirection() {
        setListener({ 0, 0, 0 }, 0);
        std::shared_ptr<VROSound> sound = newLoop(_mono, VROSoundType::Spatial);
        sound->setTransformedPosition({ -2, 0, 0 });
        settle();
        Output output = render(0.5f);
        expect(output.leftRms() > 0.01f && output.leftRms() > 1.3f * output.rightRms(),
               "a source at -X is louder on the left", output.leftRms(), output.rightRms());

        setListener({ 0, 0, 0 }, M_PI);
        settle();
        output = render(0.5f);
        expect(output.rightRms() > 1.3f * output.leftRms(),
               "it is louder on the right once the listener turns around", output.leftRms(), output.rightRms());

        setListener({ -4, 0, 0 }, 0);
        settle();
        output = render(0.5f);
        expect(output.rightRms() > 1.3f * output.leftRms(),
               "it is louder on the right once the listener has walked past it", output.leftRms(), output.rightRms());
        setListener({ 0, 0, 0 }, 0);
    }

    void testRolloff() {
        std::shared_ptr<VROSound> sound = newLoop(_mono, VROSoundType::Spatial);
        auto ratio = [&](VROSoundRolloffModel model) {
            sound->setDistanceRolloffModel(model, 1, 21);
            sound->setTransformedPosition({ 0, 0, -2 });
            settle();
            const float near = render(0.5f).totalRms();
            sound->setTransformedPosition({ 0, 0, -11 });
            settle();
            const float far = render(0.5f).totalRms();
            return near > 0 ? far / near : -1;
        };
        float actual = ratio(VROSoundRolloffModel::Linear);
        expect(fabsf(actual - 0.5f / 0.95f) < 0.02f, "linear rolloff from 2 m to 11 m of 21 m", actual, 0.5 / 0.95);
        actual = ratio(VROSoundRolloffModel::Logarithmic);
        expect(fabsf(actual - 0.045455f / 0.475f) < 0.01f, "logarithmic rolloff", actual, 0.045455 / 0.475);
        actual = ratio(VROSoundRolloffModel::None);
        expect(fabsf(actual - 1) < 0.02f, "no rolloff", actual, 1);

        sound->setDistanceRolloffModel(VROSoundRolloffModel::Linear, 1, 21);
        sound->setTransformedPosition({ 0, 0, -30 });
        settle();
        expect(render(0.2f).totalRms() < 1e-4f, "silent beyond the maximum distance");
    }

    void testVolumeAndMute() {
        std::shared_ptr<VROSound> sound = newLoop(_mono, VROSoundType::Normal);
        settle();
        const float full = render(0.25f).totalRms();
        sound->setVolume(0.5f);
        settle();
        const float half = render(0.25f).totalRms();
        expect(fabsf(half / full - 0.5f) < 0.01f, "volume 0.5 halves the output", half, full);
        sound->setMuted(true);
        settle();
        expect(render(0.25f).totalRms() < 1e-5f, "mute is silent");
        sound->setVolume(1);
        settle();
        expect(render(0.25f).totalRms() < 1e-5f, "a volume change does not unmute");
        sound->setMuted(false);
        settle();
        const float unmuted = render(0.25f).totalRms();
        expect(fabsf(unmuted / full - 1) < 0.01f, "unmute restores the volume", unmuted, full);
    }

    void testLoopAndFinish() {
        std::shared_ptr<TestDelegate> delegate = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSound> sound = newLoop(_mono, VROSoundType::Normal);
        sound->setDelegate(delegate);
        expect(waitFor([&] { return delegate->ready == 1; }), "soundIsReady", delegate->ready);
        Output output = render(1);
        const float first = Output::rms(output.left, 4800, 9600);
        const float last = Output::rms(output.left, 43200, 48000);
        expect(first > 0.1f && fabsf(last / first - 1) < 0.05f, "a loop goes on past the clip's end", last, first);
        expect(delegate->finished == 0, "a loop does not finish");

        sound->setLoop(false);
        settle();
        render(0.5f);
        expect(render(0.25f).totalRms() < 1e-5f, "silent after the end once it no longer loops");
        expect(waitFor([&] { return delegate->finished > 0; }), "soundDidFinish");
        expect(delegate->finished == 1 && delegate->failed == 0, "it finishes once", delegate->finished);

        sound->play();
        settle();
        expect(render(0.05f).leftRms() > 0.1f, "play starts a finished sound again");
    }

    void testPauseAndSeek() {
        std::shared_ptr<VROSound> sound = _driver->newSound(_late, VROResourceType::LocalFile, VROSoundType::Normal);
        sound->play();
        _engine->waitUntilIdle();
        expect(render(0.2f).leftRms() < 1e-5f, "the clip starts with half a second of silence");
        sound->seekToTime(0.5f);
        settle();
        expect(render(0.05f).leftRms() > 0.1f, "seek reaches the tone");
        sound->pause();
        settle();
        expect(render(0.5f).leftRms() < 1e-5f, "pause is silent");
        sound->play();
        settle();
        expect(render(0.05f).leftRms() > 0.1f, "play resumes where it paused");
    }

    void testStereo() {
        std::shared_ptr<VROSound> sound = newLoop(_leftOnly, VROSoundType::Normal);
        setListener({ 0, 0, 0 }, M_PI / 2);
        settle();
        const Output output = render(0.25f);
        expect(fabsf(output.leftRms() - kAmplitude / sqrtf(2)) < 0.005f && output.rightRms() < 1e-5f,
               "a Normal sound keeps its channels whichever way the listener faces",
               output.leftRms(), output.rightRms());
        setListener({ 0, 0, 0 }, 0);
    }

    void testSoundField() {
        std::shared_ptr<TestDelegate> delegate = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSound> sound = newLoop(_soundField, VROSoundType::SoundField);
        sound->setDelegate(delegate);
        settle();
        Output output = render(0.5f);
        expect(output.leftRms() > 0.01f && output.leftRms() > 1.2f * output.rightRms(),
               "a sound field's left is on the left", output.leftRms(), output.rightRms());
        sound->setRotation(VROQuaternion(0, 1, 0, 0));
        settle();
        output = render(0.5f);
        expect(output.rightRms() > 1.2f * output.leftRms(),
               "and on the right once turned half way", output.leftRms(), output.rightRms());
        setListener({ 0, 0, 0 }, M_PI);
        settle();
        output = render(0.5f);
        expect(output.leftRms() > 1.2f * output.rightRms(),
               "and back on the left when the listener turns too", output.leftRms(), output.rightRms());
        setListener({ 0, 0, 0 }, 0);
        waitFor([&] { return delegate->ready > 0; });
        expect(delegate->failed == 0, delegate->error.empty() ? "no failure" : delegate->error.c_str());

        sound = newLoop(_soundField, VROSoundType::SoundField);
        settle();
        output = render(0.5f);
        expect(output.leftRms() > 0.01f && output.leftRms() > 1.2f * output.rightRms(),
               "a second sound field has its left on the left too", output.leftRms(), output.rightRms());
    }

    void testLoading() {
        std::shared_ptr<TestDelegate> bad = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSound> badSound = _driver->newSound(_bad, VROResourceType::LocalFile, VROSoundType::Normal);
        badSound->setDelegate(bad);
        expect(waitFor([&] { return bad->failed > 0; }) && bad->ready == 0, "a bad file fails");

        std::shared_ptr<TestDelegate> missing = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSound> missingSound =
            _driver->newSound(_bad + ".missing", VROResourceType::LocalFile, VROSoundType::Spatial);
        missingSound->setDelegate(missing);
        expect(waitFor([&] { return missing->failed > 0; }) && missing->ready == 0, "a missing file fails");

        std::shared_ptr<TestDelegate> mono = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSound> monoField =
            _driver->newSound(_mono, VROResourceType::LocalFile, VROSoundType::SoundField);
        monoField->setDelegate(mono);
        expect(waitFor([&] { return mono->failed > 0; }) && mono->ready == 0, "a mono sound field fails");

        std::shared_ptr<TestDelegate> later = std::make_shared<TestDelegate>();
        std::shared_ptr<DeferredSoundData> data = std::make_shared<DeferredSoundData>();
        std::shared_ptr<VROSound> laterSound = _driver->newSound(data, VROSoundType::Normal);
        laterSound->setDelegate(later);
        laterSound->setLoop(true);
        laterSound->play();
        settle();
        expect(render(0.1f).totalRms() < 1e-5f, "silent until its data has loaded");
        data->finish(_mono);
        settle();
        expect(render(0.1f).leftRms() > 0.1f, "plays once its data has loaded");
        expect(waitFor([&] { return later->ready == 1; }) && later->failed == 0, "and reports it is ready");
        laterSound.reset();
        settle();
        expect(render(0.1f).totalRms() < 1e-5f, "a destroyed sound stops");

        std::shared_ptr<TestDelegate> url = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSound> urlSound =
            _driver->newSound("file://" + _mono, VROResourceType::URL, VROSoundType::Normal);
        urlSound->setDelegate(url);
        expect(waitFor([&] { return url->ready > 0 || url->failed > 0; }) && url->failed == 0,
               "a URL is downloaded and becomes ready", url->ready, url->failed);
    }

    void testOneShots() {
        std::shared_ptr<DeferredSoundData> data = std::make_shared<DeferredSoundData>();
        auto play = [&](VROSoundType type, VROVector3f position, float volume) {
            return _driver->playSoundOneShot(data, type, position, volume, VROSoundRolloffModel::None, 0, 0);
        };
        expect(!play(VROSoundType::Normal, { 0, 0, 0 }, 1), "a one-shot without data is refused");
        data->path = _soundField;
        expect(!play(VROSoundType::SoundField, { 0, 0, 0 }, 1), "a sound field one-shot is refused");

        data->path = _mono;
        expect(play(VROSoundType::Normal, { 0, 0, 0 }, 0.1f), "a one-shot is accepted");
        _engine->waitUntilIdle();
        const float one = render(0.1f).leftRms();
        expect(fabsf(one - 0.1f * kAmplitude / sqrtf(2)) < 0.001f, "a one-shot plays at its volume", one);
        render(0.4f);
        _engine->waitUntilIdle();
        expect(render(0.1f).totalRms() < 1e-5f, "and once");

        for (int i = 0; i < VROSoundEngineApple::kMaxOneShotVoices + 2; i++) {
            play(VROSoundType::Normal, { 0, 0, 0 }, 0.1f);
        }
        _engine->waitUntilIdle();
        const float many = render(0.1f).leftRms();
        expect(fabsf(many / one - 8) < 0.1f, "no more than 8 plays of a clip sound at once", many / one, 8);
        render(0.4f);

        play(VROSoundType::Spatial, { 2, 0, 0 }, 1);
        _engine->waitUntilIdle();
        const Output output = render(0.2f);
        expect(output.rightRms() > 0.01f && output.rightRms() > 1.3f * output.leftRms(),
               "a spatial one-shot at +X is louder on the right", output.leftRms(), output.rightRms());
        render(0.4f);
    }

    float renderTail() {
        std::shared_ptr<VROSound> sound = _driver->newSound(_mono, VROResourceType::LocalFile, VROSoundType::Spatial);
        sound->setTransformedPosition({ 0, 0, -1 });
        sound->play();
        _engine->waitUntilIdle();
        render(0.35f);  // the clip lasts 0.25 s
        return render(0.1f).totalRms();
    }

    void testRoom() {
        const float dry = renderTail();
        _driver->setSoundRoom(10, 5, 10, "marble", "marble", "marble");
        const float wet = renderTail();
        expect(wet > 1e-4f && wet > 10 * dry, "a marble room reverberates after the sound", wet, dry);
        _driver->setSoundRoom(0, 0, 0, "", "", "");
        render(2);
        const float off = renderTail();
        expect(off < 0.1f * wet, "a room of size zero turns the reverb off", off, wet);
    }

    void testDriverPause() {
        std::shared_ptr<VROSound> sound = newLoop(_mono, VROSoundType::Normal);
        settle();
        _driver->pause();
        _engine->waitUntilIdle();
        _driver->resume();
        _engine->waitUntilIdle();
        expect(render(0.1f).leftRms() > 0.1f, "sound carries on after the renderer pauses and resumes");
    }

    // The streaming player on an engine that renders offline.
    class OfflineStream : public VROAudioPlayerStreamiOS {
    public:
        AVAudioEngine *engine = nil;

        bool prepareEngine(AVAudioEngine *newEngine) override {
            engine = newEngine;
            AVAudioFormat *format = [[[AVAudioFormat alloc] initStandardFormatWithSampleRate:kSampleRate
                                                                                   channels:2] autorelease];
            return [newEngine enableManualRenderingMode:AVAudioEngineManualRenderingModeOffline
                                                 format:format
                                      maximumFrameCount:512
                                                  error:nil];
        }
        Output render(int blocks) {
            Output output;
            AVAudioPCMBuffer *buffer = [[[AVAudioPCMBuffer alloc] initWithPCMFormat:[engine manualRenderingFormat]
                                                                      frameCapacity:512] autorelease];
            for (int i = 0; i < blocks; i++) {
                if ([engine renderOffline:512 toBuffer:buffer error:nil] != AVAudioEngineManualRenderingStatusSuccess) {
                    expect(false, "stream renders");
                    break;
                }
                output.left.insert(output.left.end(), buffer.floatChannelData[0], buffer.floatChannelData[0] + 512);
                output.right.insert(output.right.end(), buffer.floatChannelData[1], buffer.floatChannelData[1] + 512);
            }
            return output;
        }
    };

    void testStreaming() {
        expect(std::dynamic_pointer_cast<VROAudioPlayerStreamiOS>(_driver->newStreamingAudioPlayer()) != nullptr,
               "the driver makes streaming players");

        std::shared_ptr<TestDelegate> delegate = std::make_shared<TestDelegate>();
        OfflineStream stream;
        stream.setDelegate(delegate);
        stream.beginStreaming(kSampleRate, 2);
        expect(stream.isStreaming() && delegate->ready == 1, "a stream begins");
        if (!stream.isStreaming()) {
            return;
        }
        const std::vector<float> samples = tone(0.1f, kAmplitude);
        std::vector<float> interleaved;
        for (float sample : samples) {
            interleaved.push_back(sample);
            interleaved.push_back(0);
        }
        stream.play();
        expect(stream.pushSamples(interleaved.data(), interleaved.size()) == interleaved.size(),
               "a stream takes samples");
        const Output output = stream.render(8);
        expect(fabsf(output.leftRms() - kAmplitude / sqrtf(2)) < 0.005f && output.rightRms() < 1e-5f,
               "streamed samples come through", output.leftRms(), output.rightRms());
        stream.render(8);
        expect(stream.render(4).totalRms() < 1e-5f, "a drained stream is silent");
    }

    void testAudioPlayer() {
        std::shared_ptr<TestDelegate> bad = std::make_shared<TestDelegate>();
        std::shared_ptr<VROAudioPlayer> badPlayer = _driver->newAudioPlayer(_bad, true);
        badPlayer->setDelegate(bad);
        badPlayer->setup();
        expect(bad->failed == 1 && bad->ready == 0, "a player fails on a bad file", bad->failed, bad->ready);

        std::shared_ptr<TestDelegate> good = std::make_shared<TestDelegate>();
        std::shared_ptr<VROAudioPlayer> player =
            _driver->newAudioPlayer(VROSoundDataGVR::create(_mono, VROResourceType::LocalFile));
        player->pause();
        player->setDelegate(good);
        player->setup();
        expect(good->ready == 1 && good->failed == 0, "a player opens sound data", good->ready, good->failed);
    }

    // An engine of its own on the real output: with a device the (silent) sound finishes,
    // without one it reports a failure. A virtual device may accept it and never run.
    void testOutputDevice() {
        std::shared_ptr<TestDelegate> delegate = std::make_shared<TestDelegate>();
        std::shared_ptr<VROSoundEngineApple> engine = VROSoundEngineApple::create();
        std::shared_ptr<VROSoundApple> sound =
            VROSoundApple::create(_mono, VROResourceType::LocalFile, engine, VROSoundType::Normal);
        sound->setDelegate(delegate);
        sound->setVolume(0);
        sound->play();
        waitFor([&] { return delegate->finished + delegate->failed > 0; });
        expect(delegate->finished + delegate->failed <= 1 && delegate->ready == 1,
               "a sound on the output device finishes or fails", delegate->finished, delegate->failed);
        if (delegate->failed > 0) {
            printf("      %s\n", delegate->error.c_str());
        } else if (delegate->finished == 0) {
            printf("      the output device did not run\n");
        }
    }
};

} // namespace

int runSoundTests(std::shared_ptr<VRODriverVisionOS> driver) {
    gFailures = 0;
    @autoreleasepool {
#if VRO_PLATFORM_MACOS
        // There is no VROViewScene to run renderer tasks here.
        VROPlatformSetUseDirectRendererQueue(true);
#endif
        SoundTests tests(driver);
        tests.run();
    }
    printf("Sound tests: %d failed\n", gFailures);
    return gFailures;
}
