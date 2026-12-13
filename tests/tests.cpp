// Offline checks: the car-radio DSP and the ini parser. No game, no Windows audio.
#include <cmath>
#include <cstdio>
#include <vector>

#include "../src/config.hpp"
#include "../src/dsp.hpp"

static int g_fail = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } \
    } while (0)

static constexpr float kSr = 48000.0f;

// RMS of a sine at hz after `secs` of processing with params p (measured over the last half).
static float ToneRms(float hz, const sr::dsp::Params& p, float secs = 2.0f, float amp = 0.3f) {
    sr::dsp::CarRadio dsp;
    dsp.SetSampleRate(kSr);
    dsp.SetGlideMs(50);
    dsp.SetTarget(p);
    dsp.Reset();
    const std::size_t block = 480, total = static_cast<std::size_t>(secs * kSr);
    std::vector<float> buf(block * 2);
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t done = 0; done < total; done += block) {
        for (std::size_t i = 0; i < block; ++i) {
            const float v = amp * std::sin(2 * 3.14159265f * hz * static_cast<float>(done + i) / kSr);
            buf[2 * i] = buf[2 * i + 1] = v;
        }
        dsp.Process(buf.data(), block);
        if (done >= total / 2)
            for (std::size_t i = 0; i < block * 2; ++i) sum += buf[i] * buf[i], ++n;
    }
    return static_cast<float>(std::sqrt(sum / static_cast<double>(n)));
}

static void TestDsp() {
    sr::dsp::Params inCar{0.8f, 0.0f, 0.7f}, out{0.8f, 1.0f, 0.7f}, silent{0.0f, 0.0f, 0.7f}, clean{1.0f, 0.0f, 0.0f};

    // Clean and full gain: a mid tone passes nearly unchanged (0.3 amp sine -> 0.212 rms).
    CHECK(std::fabs(ToneRms(1000, clean) - 0.212f) < 0.03f);
    // Gain 0 is silence.
    CHECK(ToneRms(1000, silent) < 1e-4f);
    // Outside the car: highs are gone, lows stay.
    const float hiIn = ToneRms(6000, inCar), hiOut = ToneRms(6000, out);
    const float loIn = ToneRms(150, inCar), loOut = ToneRms(150, out);
    std::printf("6 kHz in %.4f out %.4f | 150 Hz in %.4f out %.4f\n", hiIn, hiOut, loIn, loOut);
    CHECK(hiOut < hiIn * 0.05f);
    CHECK(loOut > loIn * 0.5f);
    // Car voicing rolls off deep sub-bass.
    CHECK(ToneRms(25, inCar) < ToneRms(25, clean) * 0.6f);
    // Never clips past 1, even when driven hard.
    {
        sr::dsp::CarRadio d;
        d.SetSampleRate(kSr);
        d.SetGlideMs(1);
        d.SetTarget({1.0f, 0.0f, 1.0f});
        d.Reset();
        std::vector<float> b(960 * 2);
        float peak = 0;
        for (int k = 0; k < 100; ++k) {
            for (std::size_t i = 0; i < 960; ++i) b[2 * i] = b[2 * i + 1] = 3.0f * std::sin(0.05f * static_cast<float>(i + 960 * k));
            d.Process(b.data(), 960);
            for (float v : b) peak = std::fmax(peak, std::fabs(v));
        }
        CHECK(peak <= 1.0f);
        CHECK(!std::isnan(peak));
    }
    // Fades glide: right after Reset the gain starts at 0, no jump to full.
    {
        sr::dsp::CarRadio d;
        d.SetSampleRate(kSr);
        d.SetGlideMs(600);
        d.SetTarget({1.0f, 0.0f, 0.0f});
        d.Reset();
        std::vector<float> b(480 * 2, 0.5f);
        d.Process(b.data(), 480);
        CHECK(std::fabs(b[0]) < 0.01f);
        CHECK(d.Current().gain < 0.1f);
    }
}

static void TestConfig() {
    sr::Settings s;
    const int n = sr::ParseSettings(
        "; comment\n[station]\nname = Vice FM\napp = SPOTIFY\noff_index = 255\npause_when_off = no\n"
        "[keys]\nnext = 0x22\nprevious=33\n[audio]\nvolume = 2.5\nhear_distance = 30 ; metres\nprocess = off\n"
        "[unknown]\nx = 1\n",
        s);
    CHECK(n == 9);
    CHECK(s.stationName == "Vice FM");
    CHECK(s.appMatch == "spotify");
    CHECK(s.offIndex == 255);
    CHECK(!s.pauseWhenOff);
    CHECK(s.keyNext == 0x22);
    CHECK(s.keyPrevious == 33);
    CHECK(s.volume == 1.0f);   // clamped
    CHECK(s.hearDistance == 30.0f);
    CHECK(!s.processAudio);

    // The default file parses back to the defaults.
    sr::Settings d, e;
    CHECK(sr::ParseSettings(sr::DefaultIni(), d) >= 15);
    CHECK(d.appMatch == e.appMatch && d.keyNext == e.keyNext && d.volume == e.volume && d.offIndex == e.offIndex &&
          d.carTone == e.carTone && d.fadeMs == e.fadeMs && d.stationName == e.stationName);

    // Bad values keep the default.
    sr::Settings b;
    sr::ParseSettings("[keys]\nnext = banana\n[audio]\nvolume = loud\n", b);
    CHECK(b.keyNext == 0xDD && b.volume == 0.85f);
}

int main() {
    TestDsp();
    TestConfig();
    std::printf(g_fail ? "%d check(s) failed\n" : "all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
