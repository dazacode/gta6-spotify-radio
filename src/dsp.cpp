#include "dsp.hpp"

#include <algorithm>
#include <cmath>

namespace sr::dsp {
namespace {
constexpr float kPi = 3.14159265358979f;

float Lerp(float a, float b, float t) { return a + (b - a) * t; }
// Frequencies glide on a log scale, so a sweep sounds even.
float LerpHz(float a, float b, float t) { return std::exp(Lerp(std::log(a), std::log(b), t)); }
float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }
float SoftClip(float x) {  // transparent below ~0.8, rounds peaks above
    const float a = std::fabs(x);
    if (a < 0.8f) return x;
    const float over = (a - 0.8f) / 0.2f;
    return std::copysign(0.8f + 0.2f * (over / (1.0f + over)), x);
}
}  // namespace

// RBJ audio EQ cookbook.
void Biquad::LowPass(float sr, float hz, float q) {
    const float w = 2 * kPi * std::min(hz, sr * 0.45f) / sr, c = std::cos(w), al = std::sin(w) / (2 * q), a0 = 1 + al;
    b0 = (1 - c) / 2 / a0; b1 = (1 - c) / a0; b2 = b0; a1 = -2 * c / a0; a2 = (1 - al) / a0;
}
void Biquad::HighPass(float sr, float hz, float q) {
    const float w = 2 * kPi * hz / sr, c = std::cos(w), al = std::sin(w) / (2 * q), a0 = 1 + al;
    b0 = (1 + c) / 2 / a0; b1 = -(1 + c) / a0; b2 = b0; a1 = -2 * c / a0; a2 = (1 - al) / a0;
}
void Biquad::Peak(float sr, float hz, float q, float db) {
    const float A = std::pow(10.0f, db / 40), w = 2 * kPi * hz / sr, c = std::cos(w), al = std::sin(w) / (2 * q);
    const float a0 = 1 + al / A;
    b0 = (1 + al * A) / a0; b1 = -2 * c / a0; b2 = (1 - al * A) / a0; a1 = -2 * c / a0; a2 = (1 - al / A) / a0;
}
void Biquad::LowShelf(float sr, float hz, float db) {
    const float A = std::pow(10.0f, db / 40), w = 2 * kPi * hz / sr, c = std::cos(w), s = std::sin(w);
    const float al = s / 2 * std::sqrt(2.0f), sa = 2 * std::sqrt(A) * al;
    const float a0 = (A + 1) + (A - 1) * c + sa;
    b0 = A * ((A + 1) - (A - 1) * c + sa) / a0;
    b1 = 2 * A * ((A - 1) - (A + 1) * c) / a0;
    b2 = A * ((A + 1) - (A - 1) * c - sa) / a0;
    a1 = -2 * ((A - 1) + (A + 1) * c) / a0;
    a2 = ((A + 1) + (A - 1) * c - sa) / a0;
}

void CarRadio::SetSampleRate(float sr) {
    sr_ = sr > 1000 ? sr : 48000.0f;
    designedOutside_ = designedTone_ = -1.0f;
    Redesign();
}

void CarRadio::Reset() {
    for (Biquad* b : {&hp_, &lp_, &body_, &presence_}) b->z1[0] = b->z1[1] = b->z2[0] = b->z2[1] = 0;
    env_ = 0;
    cur_ = target_;
    cur_.gain = 0;  // always fade in
    designedOutside_ = designedTone_ = -1.0f;
    Redesign();
}

// Filters follow (outside, carTone). In the car: a car door speaker (no deep sub, rolled-off air, a little
// low-mid body and presence). Outside: the cabin and glass leave only the lows and low mids.
void CarRadio::Redesign() {
    const float o = Clamp01(cur_.outside), t = Clamp01(cur_.carTone);
    if (std::fabs(o - designedOutside_) < 0.004f && std::fabs(t - designedTone_) < 0.004f) return;
    designedOutside_ = o;
    designedTone_ = t;
    const float insideLp = LerpHz(20000.0f, 9500.0f, t);
    hp_.HighPass(sr_, LerpHz(25.0f, 75.0f, std::max(t, o)), 0.707f);
    lp_.LowPass(sr_, LerpHz(insideLp, 650.0f, o), 0.707f);
    body_.Peak(sr_, 135.0f, 0.9f, Lerp(2.5f * t, 6.0f, o));
    presence_.Peak(sr_, 2600.0f, 1.1f, Lerp(2.0f * t, -6.0f, o));
}

void CarRadio::Process(float* lr, std::size_t frames) {
    if (!lr || frames == 0) return;
    // Glide the parameters once per block; the gain also ramps inside the block (no zipper noise).
    const float blockMs = 1000.0f * static_cast<float>(frames) / sr_;
    const float k = glideMs_ <= 1.0f ? 1.0f : 1.0f - std::exp(-blockMs / glideMs_);
    const float g0 = cur_.gain;
    cur_.gain += (Clamp01(target_.gain) - cur_.gain) * k;
    cur_.outside += (Clamp01(target_.outside) - cur_.outside) * k;
    cur_.carTone += (Clamp01(target_.carTone) - cur_.carTone) * k;
    Redesign();

    const float o = Clamp01(cur_.outside), t = Clamp01(cur_.carTone);
    const float width = Lerp(Lerp(1.0f, 0.75f, t), 0.15f, o);   // outside: nearly mono
    const float makeup = Lerp(1.0f, 1.25f, o);                    // the low-pass removes energy
    const float thresh = 0.25f, ratio = Lerp(1.0f, 2.5f, std::max(t, o));
    const float att = 1.0f - std::exp(-1.0f / (0.005f * sr_)), rel = 1.0f - std::exp(-1.0f / (0.150f * sr_));

    for (std::size_t i = 0; i < frames; ++i) {
        const float g = g0 + (cur_.gain - g0) * (static_cast<float>(i + 1) / static_cast<float>(frames));
        float l = lr[2 * i], r = lr[2 * i + 1];
        const float m = (l + r) * 0.5f, s = (l - r) * 0.5f * width;
        l = m + s;
        r = m - s;
        float ch[2] = {l, r};
        for (int c = 0; c < 2; ++c) {
            float x = ch[c];
            x = hp_.Run(c, x);
            x = lp_.Run(c, x);
            x = body_.Run(c, x);
            x = presence_.Run(c, x);
            ch[c] = x;
        }
        // A gentle compressor, like a car stereo's loudness: linked across both channels.
        const float peak = std::max(std::fabs(ch[0]), std::fabs(ch[1]));
        env_ += (peak - env_) * (peak > env_ ? att : rel);
        float cg = 1.0f;
        if (ratio > 1.0f && env_ > thresh) cg = std::pow(env_ / thresh, 1.0f / ratio - 1.0f);
        const float out = g * cg * makeup;
        lr[2 * i] = SoftClip(ch[0] * out);
        lr[2 * i + 1] = SoftClip(ch[1] * out);
    }
}

}  // namespace sr::dsp
