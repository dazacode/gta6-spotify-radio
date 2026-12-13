// The sound of a car radio: pure maths, no Windows, testable offline.
// Interleaved stereo float. Parameters glide (no clicks) towards their targets.
#pragma once
#include <cstddef>

namespace sr::dsp {

struct Params {
    float gain = 0.0f;      // overall level 0..1 (fades, menus, volume setting, distance)
    float outside = 0.0f;   // 0 = in the car, 1 = outside it (heavy low-pass, narrow, a bit of body boom)
    float carTone = 0.7f;   // 0 = clean, 1 = full car-speaker voicing in the car
};

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] = {0, 0}, z2[2] = {0, 0};
    void LowPass(float sr, float hz, float q);
    void HighPass(float sr, float hz, float q);
    void Peak(float sr, float hz, float q, float db);
    void LowShelf(float sr, float hz, float db);
    float Run(int ch, float x) {
        float y = b0 * x + z1[ch];
        z1[ch] = b1 * x - a1 * y + z2[ch];
        z2[ch] = b2 * x - a2 * y;
        return y;
    }
};

class CarRadio {
public:
    void SetSampleRate(float sr);
    void SetTarget(const Params& p) { target_ = p; }
    const Params& Current() const { return cur_; }
    // Glide time constant for parameter changes, in ms.
    void SetGlideMs(float ms) { glideMs_ = ms; }
    void Process(float* lr, std::size_t frames);
    void Reset();

private:
    void Redesign();
    float sr_ = 48000.0f, glideMs_ = 600.0f;
    Params target_{}, cur_{};
    float designedOutside_ = -1.0f, designedTone_ = -1.0f;
    Biquad hp_, lp_, body_, presence_;
    float env_ = 0.0f;   // compressor envelope
};

}  // namespace sr::dsp
