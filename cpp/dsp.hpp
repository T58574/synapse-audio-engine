#pragma once

#include <cmath>
#include <cstring>
#include <algorithm>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const float EQ_FREQS[10] = { 31.25f, 62.5f, 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 4000.0f, 8000.0f, 16000.0f };

struct BiquadFilter {
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float x1[2] = {0.0f, 0.0f};
    float x2[2] = {0.0f, 0.0f};
    float y1[2] = {0.0f, 0.0f};
    float y2[2] = {0.0f, 0.0f};

    void reset() {
        x1[0] = x1[1] = x2[0] = x2[1] = 0.0f;
        y1[0] = y1[1] = y2[0] = y2[1] = 0.0f;
    }

    void init_peaking(float sample_rate, float frequency, float q, float db_gain) {
        float w0 = 2.0f * 3.14159265358979323846f * frequency / sample_rate;
        float alpha = sinf(w0) / (2.0f * q);
        float A = powf(10.0f, db_gain / 40.0f);
        float cos_w0 = cosf(w0);
        float a0 = 1.0f + alpha / A;
        b0 = (1.0f + alpha * A) / a0;
        b1 = (-2.0f * cos_w0) / a0;
        b2 = (1.0f - alpha * A) / a0;
        a1 = (-2.0f * cos_w0) / a0;
        a2 = (1.0f - alpha / A) / a0;
    }

    void init_lowpass(float sample_rate, float frequency, float q) {
        float w0 = 2.0f * 3.14159265358979323846f * frequency / sample_rate;
        float cos_w0 = cosf(w0);
        float alpha = sinf(w0) / (2.0f * q);
        float a0 = 1.0f + alpha;
        b0 = ((1.0f - cos_w0) * 0.5f) / a0;
        b1 = (1.0f - cos_w0) / a0;
        b2 = ((1.0f - cos_w0) * 0.5f) / a0;
        a1 = (-2.0f * cos_w0) / a0;
        a2 = (1.0f - alpha) / a0;
    }

    void init_highpass(float sample_rate, float frequency, float q) {
        float w0 = 2.0f * 3.14159265358979323846f * frequency / sample_rate;
        float cos_w0 = cosf(w0);
        float alpha = sinf(w0) / (2.0f * q);
        float a0 = 1.0f + alpha;
        b0 = ((1.0f + cos_w0) * 0.5f) / a0;
        b1 = -(1.0f + cos_w0) / a0;
        b2 = ((1.0f + cos_w0) * 0.5f) / a0;
        a1 = (-2.0f * cos_w0) / a0;
        a2 = (1.0f - alpha) / a0;
    }

    void process(const float* in, float* out) {
        for (int c = 0; c < 2; ++c) {
            float x = in[c];
            float y = b0 * x + b1 * x1[c] + b2 * x2[c] - a1 * y1[c] - a2 * y2[c];
            if (std::isnan(y) || std::isinf(y)) {
                y = 0.0f;
            }
            x2[c] = x1[c];
            x1[c] = x;
            y2[c] = y1[c];
            y1[c] = y;
            out[c] = y;
        }
    }
};

// 24 dB/oct Linkwitz-Riley (LR4) 3-band DJ Isolator (Low < 260 Hz, Mid 260..3800 Hz, High > 3800 Hz)
// with per-sample gain smoothing for click-free full-kill (0.0) bass swaps.
struct EqFilter {
    BiquadFilter lp_low_1, lp_low_2;
    BiquadFilter hp_low_1, hp_low_2;
    BiquadFilter lp_high_1, lp_high_2;
    BiquadFilter hp_high_1, hp_high_2;
    float configured_sr = 0.0f;

    float bass_gain = 1.0f;
    float mid_gain = 1.0f;
    float treble_gain = 1.0f;

    float cur_bass = 1.0f;
    float cur_mid = 1.0f;
    float cur_treble = 1.0f;

    void configure(float sample_rate) {
        if (sample_rate <= 0.0f) sample_rate = 44100.0f;
        if (fabsf(configured_sr - sample_rate) < 1.0f) return;
        configured_sr = sample_rate;
        const float q = 0.70710678f;
        lp_low_1.init_lowpass(sample_rate, 260.0f, q);
        lp_low_2.init_lowpass(sample_rate, 260.0f, q);
        hp_low_1.init_highpass(sample_rate, 260.0f, q);
        hp_low_2.init_highpass(sample_rate, 260.0f, q);
        lp_high_1.init_lowpass(sample_rate, 3800.0f, q);
        lp_high_2.init_lowpass(sample_rate, 3800.0f, q);
        hp_high_1.init_highpass(sample_rate, 3800.0f, q);
        hp_high_2.init_highpass(sample_rate, 3800.0f, q);
    }

    void reset() {
        lp_low_1.reset();
        lp_low_2.reset();
        hp_low_1.reset();
        hp_low_2.reset();
        lp_high_1.reset();
        lp_high_2.reset();
        hp_high_1.reset();
        hp_high_2.reset();
        cur_bass = bass_gain;
        cur_mid = mid_gain;
        cur_treble = treble_gain;
    }

    void process(const float* in_frame, float* out_frame, float sample_rate) {
        configure(sample_rate);
        // Smooth gains (~9ms time constant at 44.1 kHz) so bar-snapped bass kills never click
        const float smooth = 0.0025f;
        cur_bass += (bass_gain - cur_bass) * smooth;
        cur_mid += (mid_gain - cur_mid) * smooth;
        cur_treble += (treble_gain - cur_treble) * smooth;

        // Fast bypass when isolator is unity
        if (fabsf(cur_bass - 1.0f) < 1e-4f && fabsf(cur_mid - 1.0f) < 1e-4f && fabsf(cur_treble - 1.0f) < 1e-4f) {
            out_frame[0] = in_frame[0];
            out_frame[1] = in_frame[1];
            return;
        }

        float low1[2], low[2];
        lp_low_1.process(in_frame, low1);
        lp_low_2.process(low1, low);

        float mh1[2], mh[2];
        hp_low_1.process(in_frame, mh1);
        hp_low_2.process(mh1, mh);

        float mid1[2], mid[2];
        lp_high_1.process(mh, mid1);
        lp_high_2.process(mid1, mid);

        float high1[2], high[2];
        hp_high_1.process(mh, high1);
        hp_high_2.process(high1, high);

        out_frame[0] = low[0] * cur_bass + mid[0] * cur_mid + high[0] * cur_treble;
        out_frame[1] = low[1] * cur_bass + mid[1] * cur_mid + high[1] * cur_treble;
    }
};

struct Limiter {
    float envelope = 0.0f;
    float threshold = 0.95f; 
    float attack = 0.9999f;
    float release = 0.992f;
    float boost_db = 0.0f;

    void reset() {
        envelope = 0.0f;
    }

    void process(float* frame) {
        float boost_gain = powf(10.0f, boost_db / 20.0f);
        float l = frame[0] * boost_gain;
        float r = frame[1] * boost_gain;
        float peak = std::max(fabsf(l), fabsf(r));
        if (peak > envelope) {
            envelope = envelope + (1.0f - attack) * (peak - envelope);
        } else {
            envelope = envelope + (1.0f - release) * (peak - envelope);
        }
        float gain = 1.0f;
        if (envelope > threshold) {
            gain = threshold / envelope;
        }
        frame[0] = l * gain;
        frame[1] = r * gain;
    }
};

struct DelayLine {
    std::vector<float> buffer;
    size_t write_ptr = 0;
    void init(int size) {
        buffer.assign(size, 0.0f);
        write_ptr = 0;
    }
    void reset() {
        if (!buffer.empty()) {
            std::fill(buffer.begin(), buffer.end(), 0.0f);
        }
        write_ptr = 0;
    }
    float read(int delay_samples) {
        if (buffer.empty()) return 0.0f;
        int read_ptr = (int)write_ptr - delay_samples;
        while (read_ptr < 0) read_ptr += buffer.size();
        return buffer[read_ptr % buffer.size()];
    }
    void write(float val) {
        if (buffer.empty()) return;
        buffer[write_ptr] = val;
        write_ptr = (write_ptr + 1) % buffer.size();
    }
};

struct Reverb {
    DelayLine delay_l;
    DelayLine delay_r;
    float room_size = 0.6f;
    float mix = 0.0f;
    float wet_l_prev = 0.0f;
    float wet_r_prev = 0.0f;
    bool initialized = false;

    void init(int sample_rate) {
        delay_l.init((int)(sample_rate * 0.25f));
        delay_r.init((int)(sample_rate * 0.28f));
        wet_l_prev = 0.0f;
        wet_r_prev = 0.0f;
        initialized = true;
    }

    void reset() {
        delay_l.reset();
        delay_r.reset();
        wet_l_prev = 0.0f;
        wet_r_prev = 0.0f;
    }

    void process(float* frame, int sample_rate) {
        if (!initialized) init(sample_rate);
        if (mix <= 0.0f) return;
        
        float wet_l = delay_l.read((int)(sample_rate * 0.045f)) + 0.35f * delay_r.read((int)(sample_rate * 0.085f));
        float wet_r = delay_r.read((int)(sample_rate * 0.055f)) + 0.35f * delay_l.read((int)(sample_rate * 0.095f));

        wet_l_prev = wet_l_prev + 0.25f * (wet_l - wet_l_prev);
        wet_r_prev = wet_r_prev + 0.25f * (wet_r - wet_r_prev);

        float dry_l = frame[0];
        float dry_r = frame[1];

        delay_l.write(dry_l + wet_l_prev * room_size);
        delay_r.write(dry_r + wet_r_prev * room_size);

        frame[0] = dry_l * (1.0f - mix) + wet_l_prev * mix;
        frame[1] = dry_r * (1.0f - mix) + wet_r_prev * mix;
    }
};

struct BassEnhancer {
    float lp_state[2] = {0.0f, 0.0f};
    float amount = 0.0f;

    void reset() {
        lp_state[0] = lp_state[1] = 0.0f;
    }

    void process(float* frame, float sample_rate) {
        if (amount <= 0.0f) return;
        float alpha = (float)exp(-2.0 * 3.14159265358979323846 * 120.0 / sample_rate);
        for (int c = 0; c < 2; ++c) {
            float in = frame[c];
            lp_state[c] = lp_state[c] + (1.0f - alpha) * (in - lp_state[c]);
            float bass = lp_state[c];
            float harmonics = sinf(bass * 1.6f);
            frame[c] = in + harmonics * amount * 0.3f;
        }
    }
};

struct Exciter {
    float hp_state[2] = {0.0f, 0.0f};
    float amount = 0.0f;

    void reset() {
        hp_state[0] = hp_state[1] = 0.0f;
    }

    void process(float* frame, float sample_rate) {
        if (amount <= 0.0f) return;
        float alpha = (float)exp(-2.0 * 3.14159265358979323846 * 5500.0 / sample_rate);
        for (int c = 0; c < 2; ++c) {
            float in = frame[c];
            float hp = in - (hp_state[c] + (1.0f - alpha) * (in - hp_state[c]));
            hp_state[c] = hp_state[c] + (1.0f - alpha) * (in - hp_state[c]);
            float saturated = tanhf(hp * 2.5f);
            frame[c] = in + saturated * amount * 0.25f;
        }
    }
};
