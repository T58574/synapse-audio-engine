#pragma once

#include <vector>
#include <complex>
#include "miniaudio.h"

extern int g_sample_rate;
void engine_log(const char* level, const char* fmt, ...);
#ifndef ENGINE_LOGI
#define ENGINE_LOGI(...) engine_log("INFO", __VA_ARGS__)
#define ENGINE_LOGW(...) engine_log("WARN", __VA_ARGS__)
#define ENGINE_LOGE(...) engine_log("ERROR", __VA_ARGS__)
#endif

struct AudioAnalysisResult {
    double duration = 0.0;
    double bpm = 120.0;
    const char* key = "8A";
    std::vector<float> waveform;
    double beat_offset_sec = 0.0;
    double mix_in_sec = 0.0;
    double mix_out_sec = 0.0;
    double loudness_db = -14.0;
    float energy = 0.5f;
    float bass_ratio = 0.33f;
    float brightness = 0.5f;
    float percussiveness = 0.5f;
};

ma_result init_decoder_fixed(const char* file_path, ma_decoder* dec);
double compute_decoder_duration(ma_decoder* dec);
void fft(std::vector<std::complex<double>>& a);
const char* get_camelot_key(int key_index, bool is_minor);
const char* get_shifted_key(const char* camelot, int semitones);
bool keys_compatible(const char* k1, const char* k2);

void analyze_audio_v2(const char* file_path, AudioAnalysisResult& out);
void analyze_audio(const char* file_path, double* out_duration, double* out_bpm, const char** out_key, std::vector<float>& out_waveform);

void build_deck_rgb_waveform(
    const char* file_path,
    std::vector<float>& out_low,
    std::vector<float>& out_mid,
    std::vector<float>& out_high,
    double bin_sec
);

void detect_phrase_structure(
    const std::vector<float>& wf_low,
    const std::vector<float>& wf_mid,
    const std::vector<float>& wf_high,
    double bin_sec,
    double duration,
    double bpm,
    double beat_offset_sec,
    double& out_drop_in_sec,
    double& out_outro_phrase_sec,
    double& out_refined_offset
);
