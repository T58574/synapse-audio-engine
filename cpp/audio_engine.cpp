#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif
#ifndef MA_COINIT_VALUE
#define MA_COINIT_VALUE 2 // 2 = COINIT_APARTMENTTHREADED (matches Windows GUI winit/OleInitialize)
#endif
#endif

#include <vector>
#include <string>
#include <cmath>
#include <algorithm>
#include <complex>
#include <mutex>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifdef _WIN32
#include <windows.h>
static std::wstring utf8_to_wstring(const std::string& str) {
    if (str.empty()) return L"";
    int size_needed = MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), NULL, 0);
    std::wstring wstrTo(size_needed, 0);
    MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), &wstrTo[0], size_needed);
    return wstrTo;
}
#endif

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#include "signalsmith-stretch.h"
#include "signalsmith-linear/fft.h"
#include "audio_engine.h"

// Простой лог в stderr + файл (~/.synapse/engine.log) для отладки C++ движка.
static FILE* g_log_file = nullptr;

static void engine_log_open() {
    if (g_log_file) return;
    const char* home = std::getenv("USERPROFILE");
    if (!home) home = std::getenv("HOME");
    if (!home) return;
    std::string path = std::string(home) + "/.synapse/engine.log";
#ifdef _WIN32
    std::wstring wpath = utf8_to_wstring(path);
    g_log_file = _wfopen(wpath.c_str(), L"a");
#else
    g_log_file = std::fopen(path.c_str(), "a");
#endif
}

static void engine_log(const char* level, const char* fmt, ...) {
    va_list args1;
    va_start(args1, fmt);
    va_list args2;
    va_copy(args2, args1);
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt, args1);
    va_end(args1);
    char line[1280];
    std::snprintf(line, sizeof(line), "[%-5s] %s\n", level, buf);
    va_end(args2);
    std::fwrite(line, 1, std::strlen(line), stderr);
    std::fflush(stderr);
    if (g_log_file) {
        std::fseek(g_log_file, 0, SEEK_END);
        std::fwrite(line, 1, std::strlen(line), g_log_file);
        std::fflush(g_log_file);
    }
}

#define ENGINE_LOGI(...) engine_log("INFO", __VA_ARGS__)
#define ENGINE_LOGW(...) engine_log("WARN", __VA_ARGS__)
#define ENGINE_LOGE(...) engine_log("ERROR", __VA_ARGS__)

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

struct TrackState {
    ma_decoder* decoder = nullptr;
    bool has_decoder = false;
    signalsmith::stretch::SignalsmithStretch<float> stretch;
    bool stretch_initialized = false;
    bool is_playing = false;
    double seek_position = -1.0;
    float volume = 1.0f;
    double tempo_ratio = 1.0;
    double pitch_semi = 0.0;
    double duration = 0.0;
    double bpm = 120.0;
    double beat_offset_sec = 0.0;
    double loudness_db = -14.0;
    float gain_comp = 1.0f;
    std::string key = "8A";
    std::vector<float> waveform;
    // High-resolution 50ms/bin (20 Hz) 3-band RGB waveform for VirtualDJ-style scrolling decks
    std::vector<float> wf_low;
    std::vector<float> wf_mid;
    std::vector<float> wf_high;
    double wf_bin_sec = 0.05;
    double drop_in_sec = 0.0;
    double outro_phrase_sec = 0.0;
    bool is_preloaded = false;
    float mix_volume = 1.0f;
    std::vector<float> recent_samples;
    int recent_ptr = 0;
    EqFilter eq;
    BiquadFilter eq10[10];
    float eq10_gains[10] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    Limiter limiter;
    Reverb reverb;
    BassEnhancer bass_enhancer;
    Exciter exciter;
    float stereo_width = 1.0f;
    std::mutex mtx;
};

static ma_device g_device;
static bool g_device_initialized = false;
static std::string g_device_id_hex = "default";

static std::string device_id_to_hex(const ma_device_id& id) {
    char buf[1024];
    char* p = buf;
    const unsigned char* bytes = (const unsigned char*)&id;
    for (size_t i = 0; i < sizeof(ma_device_id); i++) {
        p += sprintf(p, "%02x", bytes[i]);
    }
    return std::string(buf);
}

static ma_device_id hex_to_device_id(const std::string& hex) {
    ma_device_id id;
    memset(&id, 0, sizeof(ma_device_id));
    if (hex.length() != sizeof(ma_device_id) * 2) {
        return id;
    }
    unsigned char* bytes = (unsigned char*)&id;
    for (size_t i = 0; i < sizeof(ma_device_id); i++) {
        unsigned int val;
        sscanf(hex.substr(i * 2, 2).c_str(), "%x", &val);
        bytes[i] = (unsigned char)val;
    }
    return id;
}

static std::string json_escape(const std::string& str) {
    std::string escaped = "\"";
    for (char c : str) {
        if (c == '\\') escaped += "\\\\";
        else if (c == '"') escaped += "\\\"";
        else if (c == '\n') escaped += "\\n";
        else if (c == '\r') escaped += "\\r";
        else if (c == '\t') escaped += "\\t";
        else if ((unsigned char)c < 32) {
            char buf[8];
            sprintf(buf, "\\u%04x", (int)c);
            escaped += buf;
        } else {
            escaped += c;
        }
    }
    escaped += "\"";
    return escaped;
}

static TrackState g_tracks[2];
static bool g_automix_enabled = false;
static int g_mixer_state = 0;
static double g_crossfade_elapsed = 0.0;
static double g_crossfade_duration = 8.0;
static int g_automix_mode = 0;
static int g_automix_bars = 8;
static bool g_automix_beat_sync = true;
static bool g_automix_bass_swap = true;
static double g_transition_start_tempo = 1.0;
static double g_sync_from_bpm = 120.0;
static double g_sync_to_bpm = 120.0;
static bool g_sync_master_active = false;
static double g_last_transition_progress = 0.0;

struct PendingTransition {
    bool armed = false;
    int from_slot = 0;
    int to_slot = 1;
    double target_in_sec = 0.0;
};
static PendingTransition g_pending_transition;
static std::mutex g_pending_mtx;
static int g_sample_rate = 44100;
static int g_channels = 2;

static const double major_template[12] = {6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88};
static const double minor_template[12] = {6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17};

static const char* get_camelot_key(int key_index, bool is_minor) {
    int val = 0;
    if (is_minor) {
        val = ((key_index * 7) + 5) % 12;
    } else {
        val = ((key_index * 7) + 8) % 12;
    }
    if (val == 0) val = 12;
    
    static const char* buf[24] = {
        "1A", "2A", "3A", "4A", "5A", "6A", "7A", "8A", "9A", "10A", "11A", "12A",
        "1B", "2B", "3B", "4B", "5B", "6B", "7B", "8B", "9B", "10B", "11B", "12B"
    };
    int idx = val - 1;
    if (!is_minor) idx += 12;
    return buf[idx];
}

static const char* get_shifted_key(const char* camelot, int semitones) {
    bool is_minor = (camelot[strlen(camelot) - 1] == 'A');
    int idx = 0;
    if (is_minor) {
        for (int i = 0; i < 12; i++) {
            if (strcmp(get_camelot_key(i, true), camelot) == 0) {
                idx = i;
                break;
            }
        }
        return get_camelot_key((idx + semitones + 120) % 12, true);
    } else {
        for (int i = 0; i < 12; i++) {
            if (strcmp(get_camelot_key(i, false), camelot) == 0) {
                idx = i;
                break;
            }
        }
        return get_camelot_key((idx + semitones + 120) % 12, false);
    }
}

static bool keys_compatible(const char* k1, const char* k2) {
    bool m1 = (k1[strlen(k1) - 1] == 'A');
    bool m2 = (k2[strlen(k2) - 1] == 'A');
    int n1 = atoi(k1);
    int n2 = atoi(k2);
    if (n1 == n2) return true;
    if (m1 == m2) {
        int diff = abs(n1 - n2);
        if (diff == 1 || diff == 11) return true;
    }
    return false;
}

static void fft(std::vector<std::complex<double>>& a) {
    int n = a.size();
    static thread_local signalsmith::linear::SimpleFFT<double> fft_helper(0);
    static thread_local size_t current_size = 0;
    if (current_size != n) {
        fft_helper.resize(n);
        current_size = n;
    }
    std::vector<std::complex<double>> out(n);
    fft_helper.fft(a.data(), out.data());
    a = std::move(out);
}

// Создаёт декодер с фиксированным выходным форматом: f32, 2 канала, 44100 Гц.
// Это критично: без явного формата dec.outputSampleRate/outputChannels могут
// быть нулевыми/моно, а ma_decoder_get_length_in_pcm_frames для MP3 без
// Xing/LAME-заголовка часто возвращает 0 — отсюда баг "0:00".
static ma_result init_decoder_fixed(const char* file_path, ma_decoder* dec) {
    ma_decoder_config cfg = ma_decoder_config_init(
        ma_format_f32, 2, g_sample_rate);
#ifdef _WIN32
    std::wstring wpath = utf8_to_wstring(file_path);
    return ma_decoder_init_file_w(wpath.c_str(), &cfg, dec);
#else
    return ma_decoder_init_file(file_path, &cfg, dec);
#endif
}

// Надёжно вычисляет длительность в секундах. Сначала пробует быстрый путь
// через ma_decoder_get_length_in_pcm_frames; если он возвращает 0 (типично
// для VBR MP3 без заголовка), делает полный проход подсчёта фреймов.
static double compute_decoder_duration(ma_decoder* dec) {
    ma_uint64 total_frames = 0;
    ma_result r = ma_decoder_get_length_in_pcm_frames(dec, &total_frames);
    if (r == MA_SUCCESS && total_frames > 0 && dec->outputSampleRate > 0) {
        ENGINE_LOGI("duration: fast path frames=%llu sr=%u",
                    (unsigned long long)total_frames, dec->outputSampleRate);
        return (double)total_frames / (double)dec->outputSampleRate;
    }
    ENGINE_LOGW("duration: fast path дал 0/ошибку (r=%d), выполняю полный проход", (int)r);
    ma_uint64 cursor_before = 0;
    ma_decoder_get_cursor_in_pcm_frames(dec, &cursor_before);

    // Полный проход: читаем чанками и суммируем.
    const int chunk = 8192;
    std::vector<float> tmp(chunk * dec->outputChannels);
    ma_uint64 total = 0;
    while (true) {
        ma_uint64 read = 0;
        ma_decoder_read_pcm_frames(dec, tmp.data(), chunk, &read);
        if (read == 0) break;
        total += read;
    }
    // Возвращаем курсор в начало, чтобы дальше декодер можно было
    // использовать для воспроизведения/анализа BPM.
    ma_decoder_seek_to_pcm_frame(dec, 0);
    double dur = dec->outputSampleRate > 0 ? (double)total / (double)dec->outputSampleRate : 0.0;
    ENGINE_LOGI("duration: full scan frames=%llu sr=%u -> %.3fs",
                (unsigned long long)total, dec->outputSampleRate, dur);
    return dur;
}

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

static void analyze_audio_v2(const char* file_path, AudioAnalysisResult& out) {
    ENGINE_LOGI("analyze_audio_v2: %s", file_path);
    ma_decoder dec;
    if (init_decoder_fixed(file_path, &dec) != MA_SUCCESS) {
        ENGINE_LOGE("analyze_audio_v2: ma_decoder_init_file FAILED for %s", file_path);
        return;
    }
    ENGINE_LOGI("analyze_audio_v2: decoder sr=%u ch=%u", dec.outputSampleRate, dec.outputChannels);

    double duration = compute_decoder_duration(&dec);
    out.duration = duration;
    out.mix_in_sec = 0.0;
    out.mix_out_sec = duration > 8.0 ? duration - 8.0 : duration;

    // Single pass for waveform peaks and 2-second RMS energy curve (for loudness & cue points).
    std::vector<float> peaks;
    std::vector<float> rms_chunks;
    int chunk_size = (int)(dec.outputSampleRate * 2.0);
    if (chunk_size < 1) chunk_size = 1;
    std::vector<float> chunk_buf(chunk_size * dec.outputChannels);
    while (true) {
        ma_uint64 read_frames = 0;
        ma_decoder_read_pcm_frames(&dec, chunk_buf.data(), chunk_size, &read_frames);
        if (read_frames == 0) break;
        float max_val = 0.0f;
        double sum_sq = 0.0;
        ma_uint64 total_samples = read_frames * dec.outputChannels;
        for (ma_uint64 i = 0; i < total_samples; i++) {
            float s = chunk_buf[i];
            float val = fabsf(s);
            if (val > max_val) max_val = val;
            sum_sq += (double)s * (double)s;
        }
        peaks.push_back(max_val);
        float rms = total_samples > 0 ? (float)sqrt(sum_sq / (double)total_samples) : 0.0f;
        rms_chunks.push_back(rms);
    }
    out.waveform = peaks;

    // Compute integrated loudness (active RMS dB) and musical mix-in / mix-out cue points.
    if (!rms_chunks.empty()) {
        std::vector<float> sorted_rms = rms_chunks;
        std::sort(sorted_rms.begin(), sorted_rms.end());
        float p75_rms = sorted_rms[(size_t)(sorted_rms.size() * 0.75)];
        if (p75_rms < 1e-4f) p75_rms = 1e-4f;

        double active_sq = 0.0;
        int active_count = 0;
        float gate = p75_rms * 0.2f;
        for (float r : rms_chunks) {
            if (r >= gate) {
                active_sq += (double)r * (double)r;
                active_count++;
            }
        }
        double mean_rms = active_count > 0 ? sqrt(active_sq / active_count) : (double)p75_rms;
        double db = 20.0 * log10(std::max(mean_rms, 1e-5));
        if (db < -40.0) db = -40.0;
        if (db > 0.0) db = 0.0;
        out.loudness_db = db;

        // Energy normalized roughly from [-28 dB .. -6 dB] -> [0.0 .. 1.0]
        double norm_e = (db + 28.0) / 22.0;
        if (norm_e < 0.0) norm_e = 0.0;
        if (norm_e > 1.0) norm_e = 1.0;
        out.energy = (float)norm_e;

        // Mix-in: first 2s chunk where energy reaches 25% of p75, capped at min(30s, 22% duration)
        double max_in = std::min(30.0, duration * 0.22);
        double found_in = 0.0;
        for (size_t i = 0; i < rms_chunks.size(); i++) {
            double t_sec = (double)i * 2.0;
            if (t_sec > max_in) break;
            if (rms_chunks[i] >= p75_rms * 0.25f) {
                found_in = t_sec;
                break;
            }
        }
        out.mix_in_sec = found_in;

        // Mix-out: last 2s chunk where energy stays >= 28% of p75 (keeps transitions out of dead silence)
        double min_out = duration * 0.65;
        double max_out = std::max(0.0, duration - 2.0);
        double found_out = max_out;
        for (int i = (int)rms_chunks.size() - 1; i >= 0; i--) {
            double t_sec = (double)i * 2.0;
            if (t_sec < min_out) break;
            if (rms_chunks[i] >= p75_rms * 0.28f) {
                found_out = std::min(t_sec + 2.0, max_out);
                break;
            }
        }
        out.mix_out_sec = found_out;
    }

    // BPM / beatgrid / key / spectral fingerprint on a 30s active window (25% offset for longer tracks).
    ma_uint64 analysis_start = 0;
    double analysis_start_sec = 0.0;
    if (duration > 35.0) {
        analysis_start_sec = duration * 0.25;
        analysis_start = (ma_uint64)(analysis_start_sec * dec.outputSampleRate);
    }
    ma_decoder_seek_to_pcm_frame(&dec, analysis_start);
    int analysis_frames = (int)(dec.outputSampleRate * 30.0);
    std::vector<float> analysis_buf(analysis_frames * dec.outputChannels);
    ma_uint64 read_analysis = 0;
    ma_decoder_read_pcm_frames(&dec, analysis_buf.data(), analysis_frames, &read_analysis);
    
    if (read_analysis == 0) {
        ma_decoder_uninit(&dec);
        return;
    }

    std::vector<float> mono_buf(read_analysis);
    for (ma_uint64 i = 0; i < read_analysis; i++) {
        float sum = 0.0f;
        for (ma_uint32 c = 0; c < dec.outputChannels; c++) {
            sum += analysis_buf[i * dec.outputChannels + c];
        }
        mono_buf[i] = sum / dec.outputChannels;
    }
    
    double target_fs = 200.0;
    int downsample_ratio = (int)(dec.outputSampleRate / target_fs);
    if (downsample_ratio < 1) downsample_ratio = 1;
    double actual_env_fs = (double)dec.outputSampleRate / (double)downsample_ratio;
    size_t env_size = mono_buf.size() / downsample_ratio;
    if (env_size < 2) {
        ma_decoder_uninit(&dec);
        return;
    }
    // Low-pass filter (< 150 Hz) to isolate the kick drum before BPM/beatgrid onset detection
    std::vector<float> kick_buf(mono_buf.size());
    {
        float alpha_kick = (float)exp(-2.0 * M_PI * 150.0 / (double)dec.outputSampleRate);
        float lp1 = 0.0f, lp2 = 0.0f;
        for (size_t i = 0; i < mono_buf.size(); ++i) {
            lp1 = lp1 + (1.0f - alpha_kick) * (mono_buf[i] - lp1);
            lp2 = lp2 + (1.0f - alpha_kick) * (lp1 - lp2);
            kick_buf[i] = lp2;
        }
    }

    std::vector<float> env(env_size);
    const float* src = kick_buf.data();
    float* dst = env.data();
    float inv_ratio = 1.0f / downsample_ratio;

    for (size_t i = 0; i < env_size; ++i) {
        float sum = 0.0f;
        int offset = (int)(i * downsample_ratio);

        int j = 0;
        for (; j <= downsample_ratio - 4; j += 4) {
            sum += fabsf(src[offset + j]) +
                   fabsf(src[offset + j + 1]) +
                   fabsf(src[offset + j + 2]) +
                   fabsf(src[offset + j + 3]);
        }
        for (; j < downsample_ratio; ++j) {
            sum += fabsf(src[offset + j]);
        }
        dst[i] = sum * inv_ratio;
    }
    
    std::vector<float> onset(env.size(), 0.0f);
    for (size_t i = 1; i < env.size(); i++) {
        float diff = env[i] - env[i - 1];
        onset[i] = diff > 0.0f ? diff : 0.0f;
    }
    
    int min_lag = (int)(actual_env_fs * 60.0 / 300.0);
    int max_lag = (int)(actual_env_fs * 60.0 / 60.0);
    if (max_lag >= (int)onset.size()) {
        max_lag = (int)onset.size() - 1;
    }
    if (min_lag < 1) min_lag = 1;

    std::vector<double> corrs(max_lag + 2, 0.0);
    double max_corr = -1.0;
    int best_lag = min_lag;
    for (int lag = min_lag; lag <= max_lag; lag++) {
        double corr = 0.0;
        int count = 0;
        for (size_t i = lag; i < onset.size(); i++) {
            corr += (double)onset[i] * onset[i - lag];
            count++;
        }
        if (count > 0) {
            corr /= count;
            corrs[lag] = corr;
            if (corr > max_corr) {
                max_corr = corr;
                best_lag = lag;
            }
        }
    }

    int half_lag = best_lag / 2;
    if (half_lag >= min_lag && corrs[half_lag] > max_corr * 0.55) {
        best_lag = half_lag;
    }

    double fractional_lag = (double)best_lag;
    if (best_lag > min_lag && best_lag < max_lag) {
        double alpha = corrs[best_lag - 1];
        double beta  = corrs[best_lag];
        double gamma = corrs[best_lag + 1];
        double denom = alpha - 2.0 * beta + gamma;
        if (denom != 0.0) {
            double p = 0.5 * (alpha - gamma) / denom;
            if (p >= -1.0 && p <= 1.0) {
                fractional_lag = best_lag + p;
            }
        }
    }

    double calc_bpm = 120.0;
    if (fractional_lag > 0.0) {
        calc_bpm = 60.0 * actual_env_fs / fractional_lag;
    }
    while (calc_bpm < 85.0) calc_bpm *= 2.0;
    while (calc_bpm > 175.0) calc_bpm /= 2.0;
    out.bpm = std::round(calc_bpm * 10.0) / 10.0;
    if (out.bpm < 40.0 || out.bpm > 250.0 || std::isnan(out.bpm)) {
        out.bpm = 120.0;
    }

    // Beatgrid phase detection & percussiveness by folding onset envelope modulo beat period.
    double beat_period_sec = 60.0 / out.bpm;
    int phase_bins = (int)std::round(beat_period_sec * actual_env_fs);
    if (phase_bins >= 8 && phase_bins < (int)onset.size()) {
        std::vector<double> phase_energy(phase_bins, 0.0);
        for (size_t i = 0; i < onset.size(); i++) {
            double t_sec = (double)i / actual_env_fs;
            double frac = fmod(t_sec, beat_period_sec) / beat_period_sec;
            int bin = (int)(frac * phase_bins) % phase_bins;
            if (bin < 0) bin += phase_bins;
            phase_energy[bin] += onset[i];
        }
        int best_bin = 0;
        double peak_e = 0.0;
        double sum_e = 0.0;
        for (int b = 0; b < phase_bins; b++) {
            sum_e += phase_energy[b];
            if (phase_energy[b] > peak_e) {
                peak_e = phase_energy[b];
                best_bin = b;
            }
        }
        double local_offset = ((double)best_bin / (double)phase_bins) * beat_period_sec;
        double global_offset = fmod(analysis_start_sec + local_offset, beat_period_sec);
        if (global_offset < 0.0) global_offset += beat_period_sec;
        out.beat_offset_sec = global_offset;

        double mean_e = sum_e / (double)phase_bins;
        if (mean_e > 1e-9) {
            double peak_to_mean = peak_e / mean_e;
            double perc = (peak_to_mean - 1.1) / 3.2;
            if (perc < 0.0) perc = 0.0;
            if (perc > 1.0) perc = 1.0;
            out.percussiveness = (float)perc;
        }
    }

    // Snap mix_in_sec to nearest beat grid position
    if (out.mix_in_sec > 0.0 && beat_period_sec > 0.0) {
        double beats = std::floor((out.mix_in_sec - out.beat_offset_sec) / beat_period_sec);
        double snapped = out.beat_offset_sec + std::max(0.0, beats) * beat_period_sec;
        out.mix_in_sec = snapped;
    }

    int fft_size = 4096;
    std::vector<std::complex<double>> fft_in(fft_size);
    std::vector<double> chroma(12, 0.0);
    double low_energy = 0.0;
    double total_spec_energy = 0.0;
    double centroid_num = 0.0;
    double centroid_den = 0.0;
    int step_size = fft_size / 2;
    for (size_t offset = 0; offset + fft_size <= mono_buf.size(); offset += step_size) {
        for (int i = 0; i < fft_size; i++) {
            double w = 0.5 * (1.0 - cos(2.0 * M_PI * i / (fft_size - 1)));
            fft_in[i] = std::complex<double>(mono_buf[offset + i] * w, 0.0);
        }
        fft(fft_in);
        for (int k = 1; k < fft_size / 2; k++) {
            double freq = k * (double)dec.outputSampleRate / fft_size;
            double mag = abs(fft_in[k]);
            if (freq >= 20.0 && freq <= 12000.0) {
                total_spec_energy += mag;
                if (freq <= 160.0) {
                    low_energy += mag;
                }
                centroid_num += freq * mag;
                centroid_den += mag;
            }
            if (freq >= 50.0 && freq <= 2000.0) {
                double pitch = 12.0 * log2(freq / 440.0) + 69.0;
                double bin_frac = pitch - floor(pitch);
                int bin_low = (int)floor(pitch) % 12;
                int bin_high = (bin_low + 1) % 12;
                if (bin_low < 0) bin_low += 12;
                if (bin_high < 0) bin_high += 12;
                chroma[bin_low] += mag * (1.0 - bin_frac);
                chroma[bin_high] += mag * bin_frac;
            }
        }
    }

    if (total_spec_energy > 1e-9) {
        double br = low_energy / total_spec_energy;
        double norm_bass = br / 0.50;
        if (norm_bass < 0.0) norm_bass = 0.0;
        if (norm_bass > 1.0) norm_bass = 1.0;
        out.bass_ratio = (float)norm_bass;
    }
    if (centroid_den > 1e-9) {
        double centroid_hz = centroid_num / centroid_den;
        double norm_bright = (centroid_hz - 400.0) / 4200.0;
        if (norm_bright < 0.0) norm_bright = 0.0;
        if (norm_bright > 1.0) norm_bright = 1.0;
        out.brightness = (float)norm_bright;
    }
    
    double max_r = -2.0;
    int best_key_idx = 0;
    bool best_is_minor = false;
    for (int k = 0; k < 24; k++) {
        int key_idx = k % 12;
        bool is_minor = k >= 12;
        const double* temp = is_minor ? minor_template : major_template;
        
        double sum_x = 0.0, sum_y = 0.0;
        for (int i = 0; i < 12; i++) {
            sum_x += chroma[i];
            sum_y += temp[(i - key_idx + 12) % 12];
        }
        double mean_x = sum_x / 12.0;
        double mean_y = sum_y / 12.0;
        
        double num = 0.0, den_x = 0.0, den_y = 0.0;
        for (int i = 0; i < 12; i++) {
            double diff_x = chroma[i] - mean_x;
            double diff_y = temp[(i - key_idx + 12) % 12] - mean_y;
            num += diff_x * diff_y;
            den_x += diff_x * diff_x;
            den_y += diff_y * diff_y;
        }
        double r = 0.0;
        if (den_x > 0.0 && den_y > 0.0) {
            r = num / sqrt(den_x * den_y);
        }
        if (r > max_r) {
            max_r = r;
            best_key_idx = key_idx;
            best_is_minor = is_minor;
        }
    }
    if (max_r > -1.0) {
        out.key = get_camelot_key(best_key_idx, best_is_minor);
    } else {
        out.key = "8A";
    }
    ma_decoder_uninit(&dec);
}

static void analyze_audio(const char* file_path, double* out_duration, double* out_bpm, const char** out_key, std::vector<float>& out_waveform) {
    AudioAnalysisResult res;
    analyze_audio_v2(file_path, res);
    *out_duration = res.duration;
    *out_bpm = res.bpm;
    *out_key = res.key;
    out_waveform = std::move(res.waveform);
}

static void get_audio_frames(TrackState& ts, float* out_buffer, int frame_count, int channels, int sample_rate) {
    std::lock_guard<std::mutex> lock(ts.mtx);
    if (!ts.has_decoder || !ts.decoder || !ts.is_playing) {
        memset(out_buffer, 0, frame_count * channels * sizeof(float));
        return;
    }

    auto apply_eq = [&](float* buf, int f_count) {
        for (int i = 0; i < f_count; i++) {
            float in_frame[2] = { buf[i * channels], buf[i * channels + 1] };
            float out_frame[2] = { 0.0f, 0.0f };
            ts.eq.process(in_frame, out_frame, (float)sample_rate);
            buf[i * channels] = out_frame[0];
            buf[i * channels + 1] = out_frame[1];
        }
    };

    auto apply_dsp = [&](float* buf, int f_count) {
        // 1. 10-band EQ
        for (int i = 0; i < f_count; i++) {
            float out_frame[2] = { buf[i * channels], buf[i * channels + 1] };
            for (int b = 0; b < 10; b++) {
                float tmp[2];
                ts.eq10[b].process(out_frame, tmp);
                out_frame[0] = tmp[0];
                out_frame[1] = tmp[1];
            }
            buf[i * channels] = out_frame[0];
            buf[i * channels + 1] = out_frame[1];
        }

        // 2. Enhancers (Bass, Exciter)
        for (int i = 0; i < f_count; i++) {
            float frame[2] = { buf[i * channels], buf[i * channels + 1] };
            ts.bass_enhancer.process(frame, (float)sample_rate);
            ts.exciter.process(frame, (float)sample_rate);
            buf[i * channels] = frame[0];
            buf[i * channels + 1] = frame[1];
        }

        // 3. Stereo Widener
        if (ts.stereo_width != 1.0f) {
            for (int i = 0; i < f_count; i++) {
                float l = buf[i * channels];
                float r = buf[i * channels + 1];
                float mid = (l + r) * 0.5f;
                float side = (l - r) * 0.5f;
                side *= ts.stereo_width;
                buf[i * channels] = mid + side;
                buf[i * channels + 1] = mid - side;
            }
        }

        // 4. Reverb
        for (int i = 0; i < f_count; i++) {
            float frame[2] = { buf[i * channels], buf[i * channels + 1] };
            ts.reverb.process(frame, sample_rate);
            buf[i * channels] = frame[0];
            buf[i * channels + 1] = frame[1];
        }

        // 5. Limiter / Maximizer
        for (int i = 0; i < f_count; i++) {
            float frame[2] = { buf[i * channels], buf[i * channels + 1] };
            ts.limiter.process(frame);
            buf[i * channels] = frame[0];
            buf[i * channels + 1] = frame[1];
        }
    };
    
    if (ts.seek_position >= 0.0) {
        ma_uint64 target_frame = (ma_uint64)(ts.seek_position * ts.decoder->outputSampleRate);
        ts.recent_samples.assign(1024, 0.0f);
        ts.recent_ptr = 0;
        ma_uint64 total_frames = 0;
        if (ma_decoder_get_length_in_pcm_frames(ts.decoder, &total_frames) == MA_SUCCESS) {
            if (target_frame >= total_frames) {
                target_frame = total_frames > 0 ? total_frames - 1 : 0;
            }
        }
        ma_decoder_seek_to_pcm_frame(ts.decoder, target_frame);
        ts.seek_position = -1.0;
        if (ts.stretch_initialized) {
            ts.stretch.reset();
        }
    }
    
    if (!ts.stretch_initialized) {
        ts.stretch.presetDefault(channels, sample_rate);
        ts.stretch_initialized = true;
    }

    int M = (int)round(frame_count * ts.tempo_ratio);
    if (M <= 0) M = 1;
    
    std::vector<float> temp_in(M * channels);
    ma_uint64 read_frames = 0;
    ma_decoder_read_pcm_frames(ts.decoder, temp_in.data(), M, &read_frames);
    if (read_frames < (ma_uint64)M) {
        memset(temp_in.data() + read_frames * channels, 0, (M - read_frames) * channels * sizeof(float));
        if (read_frames == 0) {
            memset(out_buffer, 0, frame_count * channels * sizeof(float));
            ts.is_playing = false;
            return;
        }
    }
    
    std::vector<float> chan_in[2];
    chan_in[0].resize(M);
    chan_in[1].resize(M);
    for (int i = 0; i < M; i++) {
        chan_in[0][i] = temp_in[i * channels];
        chan_in[1][i] = temp_in[i * channels + 1];
    }
    
    std::vector<float> chan_out[2];
    chan_out[0].resize(frame_count);
    chan_out[1].resize(frame_count);
    
    float* input_ptrs[2] = { chan_in[0].data(), chan_in[1].data() };
    float* output_ptrs[2] = { chan_out[0].data(), chan_out[1].data() };
    
    ts.stretch.setTransposeSemitones(ts.pitch_semi);
    ts.stretch.process(input_ptrs, M, output_ptrs, frame_count);
    
    float eff_vol = ts.volume * ts.gain_comp;
    for (int i = 0; i < frame_count; i++) {
        out_buffer[i * channels] = chan_out[0][i] * eff_vol;
        out_buffer[i * channels + 1] = chan_out[1][i] * eff_vol;
    }

    apply_eq(out_buffer, frame_count);
    apply_dsp(out_buffer, frame_count);

    if (ts.recent_samples.empty()) {
        ts.recent_samples.assign(1024, 0.0f);
    }
    for (int i = 0; i < frame_count; i++) {
        float mono = out_buffer[i * channels];
        if (channels > 1) {
            mono = (mono + out_buffer[i * channels + 1]) * 0.5f;
        }
        ts.recent_samples[ts.recent_ptr] = mono;
        ts.recent_ptr = (ts.recent_ptr + 1) % 1024;
    }
}

static double get_audible_position_locked(const TrackState& ts) {
    if (!ts.has_decoder || !ts.decoder || ts.decoder->outputSampleRate == 0) return 0.0;
    ma_uint64 cur = 0;
    ma_decoder_get_cursor_in_pcm_frames(ts.decoder, &cur);
    double pos = (double)cur / (double)ts.decoder->outputSampleRate;
    if (ts.stretch_initialized) {
        double lat_frames = (double)ts.stretch.inputLatency() + ts.tempo_ratio * (double)ts.stretch.outputLatency();
        pos -= lat_frames / (double)ts.decoder->outputSampleRate;
        if (pos < 0.0) pos = 0.0;
    }
    return pos;
}

static double g_actual_crossfade_duration = 8.0;

static void audio_callback(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount) {
    if (!pDevice || !pOutput || frameCount == 0) return;
    float* out = (float*)pOutput;
    int channels = pDevice->playback.channels;
    int sample_rate = pDevice->sampleRate;
    if (channels <= 0 || sample_rate <= 0) return;

    // Consume armed sample-accurate smart transition right inside the audio callback
    // so incoming deck aligns to the exact PCM cursor of the outgoing deck (zero flam!).
    {
        PendingTransition pt;
        {
            std::lock_guard<std::mutex> lk(g_pending_mtx);
            if (g_pending_transition.armed) {
                pt = g_pending_transition;
                g_pending_transition.armed = false;
            }
        }
        if (pt.armed) {
            int from_slot = pt.from_slot;
            int to_slot = pt.to_slot;
            double from_pos = 0.0;
            double from_bpm = 120.0;
            double from_beat_off = 0.0;
            bool from_playing = false;
            {
                std::lock_guard<std::mutex> lock_from(g_tracks[from_slot].mtx);
                from_playing = g_tracks[from_slot].is_playing;
                from_bpm = g_tracks[from_slot].bpm;
                from_beat_off = g_tracks[from_slot].beat_offset_sec;
                if (g_tracks[from_slot].has_decoder && g_tracks[from_slot].decoder && g_tracks[from_slot].decoder->outputSampleRate > 0) {
                    from_pos = get_audible_position_locked(g_tracks[from_slot]);
                }
            }

            std::lock_guard<std::mutex> lock_to(g_tracks[to_slot].mtx);
            TrackState& ts_to = g_tracks[to_slot];
            if (ts_to.has_decoder && ts_to.decoder) {
                double seek_to = pt.target_in_sec >= 0.0 ? pt.target_in_sec : 0.0;
                double to_bpm = ts_to.bpm;
                double start_tempo = 1.0;
                g_sync_master_active = false;

                // Auto-choose optimal phrase length (8 or 16 bars) & align incoming drop to swap bar
                int chosen_bars = g_automix_bars;
                if (from_playing && g_automix_mode == 1 && to_bpm >= 50.0) {
                    double to_bar_sec = 4.0 * (60.0 / to_bpm);
                    double drop_in = ts_to.drop_in_sec;
                    if (drop_in >= to_bar_sec * 3.5 && drop_in <= to_bar_sec * 24.0) {
                        // Incoming track has a real intro before its first drop:
                        // Choose 8 or 16 bars and cue so its drop lands right at the bass-swap midpoint (t = 0.5)!
                        chosen_bars = (drop_in >= to_bar_sec * 7.0) ? 16 : 8;
                        double half_mix_sec = (chosen_bars * 0.5) * to_bar_sec;
                        seek_to = std::max(0.0, drop_in - half_mix_sec);
                    } else {
                        // Track starts with kick immediately: 8-bar club blend with LOW KILL entry
                        chosen_bars = 8;
                    }
                    g_automix_bars = chosen_bars;
                }

                if (from_playing && g_automix_beat_sync && from_bpm >= 50.0 && to_bpm >= 50.0) {
                    // Support half-time / double-time BPM matching
                    double adj_to_bpm = to_bpm;
                    double best_dist = fabs(from_bpm / to_bpm - 1.0);
                    double d2 = fabs((from_bpm * 2.0) / to_bpm - 1.0);
                    double dh = fabs((from_bpm * 0.5) / to_bpm - 1.0);
                    if (d2 < best_dist) { best_dist = d2; adj_to_bpm = to_bpm * 0.5; }
                    if (dh < best_dist) { best_dist = dh; adj_to_bpm = to_bpm * 2.0; }

                    if (best_dist <= 0.09) {
                        start_tempo = from_bpm / adj_to_bpm;
                        g_sync_from_bpm = from_bpm;
                        g_sync_to_bpm = adj_to_bpm;
                        g_sync_master_active = true;
                    }

                    // Sample-accurate beat phase alignment using synced beat period
                    double from_period = 60.0 / from_bpm;
                    double to_period = 60.0 / adj_to_bpm;
                    double from_phase = fmod(from_pos - from_beat_off, from_period);
                    if (from_phase < 0.0) from_phase += from_period;
                    double phase_frac = from_phase / from_period;

                    double base_beats = std::floor((seek_to - ts_to.beat_offset_sec) / to_period);
                    if (base_beats < 0.0) base_beats = 0.0;
                    double aligned = ts_to.beat_offset_sec + (base_beats + phase_frac) * to_period;
                    if (aligned >= 0.0 && aligned < ts_to.duration * 0.65) {
                        seek_to = aligned;
                    }
                }

                // Always compensate Signalsmith Stretch pipeline latency so the incoming deck
                // exits the speakers phase-locked to the outgoing deck on frame 0.
                if (ts_to.stretch_initialized && ts_to.decoder->outputSampleRate > 0) {
                    double lat_frames = (double)ts_to.stretch.inputLatency() + start_tempo * (double)ts_to.stretch.outputLatency();
                    seek_to += lat_frames / (double)ts_to.decoder->outputSampleRate;
                }

                // Seek immediately on this exact callback frame
                ma_uint64 target_frame = (ma_uint64)(seek_to * ts_to.decoder->outputSampleRate);
                ma_uint64 total_frames = 0;
                if (ma_decoder_get_length_in_pcm_frames(ts_to.decoder, &total_frames) == MA_SUCCESS && total_frames > 0) {
                    if (target_frame >= total_frames) target_frame = total_frames - 1;
                }
                ma_decoder_seek_to_pcm_frame(ts_to.decoder, target_frame);
                ts_to.seek_position = -1.0;
                if (ts_to.stretch_initialized) ts_to.stretch.reset();

                ts_to.tempo_ratio = start_tempo;
                ts_to.pitch_semi = 0.0;
                if (from_playing && g_automix_mode == 1 && g_automix_bass_swap) {
                    ts_to.eq.bass_gain = 0.0f;
                    ts_to.eq.cur_bass = 0.0f;
                    ts_to.eq.mid_gain = 0.45f;
                    ts_to.eq.cur_mid = 0.45f;
                    ts_to.eq.treble_gain = 0.60f;
                    ts_to.eq.cur_treble = 0.60f;
                } else {
                    ts_to.eq.bass_gain = 1.0f;
                    ts_to.eq.mid_gain = 1.0f;
                    ts_to.eq.treble_gain = 1.0f;
                    ts_to.eq.reset();
                }
                ts_to.is_playing = true;
                ts_to.is_preloaded = false;

                if (from_playing) {
                    g_crossfade_elapsed = 0.0;
                    if (g_automix_mode == 1 && g_automix_bars > 0 && from_bpm >= 50.0) {
                        // Exact musical phrase duration: bars * 4 beats
                        double bar_dur = (double)(g_automix_bars * 4) * (60.0 / from_bpm);
                        if (bar_dur < 3.0) bar_dur = 3.0;
                        if (bar_dur > 45.0) bar_dur = 45.0;
                        g_actual_crossfade_duration = bar_dur;
                    } else {
                        g_actual_crossfade_duration = g_crossfade_duration;
                    }
                    g_transition_start_tempo = start_tempo;
                    g_last_transition_progress = 0.0;
                    g_mixer_state = (to_slot == 1) ? 1 : 3;
                    ENGINE_LOGI("audio_callback: LOCKED TRANSITION %d->%d seek=%.3fs tempo=%.4f dur=%.2fs (%d bars)",
                                from_slot, to_slot, seek_to, start_tempo, g_actual_crossfade_duration, g_automix_bars);
                } else {
                    g_transition_start_tempo = 1.0;
                    g_sync_master_active = false;
                    g_last_transition_progress = 0.0;
                    g_mixer_state = (to_slot == 0) ? 0 : 2;
                }
            }
        }
    }

    if (g_mixer_state == 1 || g_mixer_state == 3) {
        g_crossfade_elapsed += (double)frameCount / sample_rate;
    }

    // Apply profile EQ & Dual-Deck Master-Sync tempo BEFORE rendering frames so this block is already locked
    double active_t = 0.0;
    if (g_mixer_state == 1 || g_mixer_state == 3) {
        int out_slot = (g_mixer_state == 1) ? 0 : 1;
        int in_slot  = (g_mixer_state == 1) ? 1 : 0;

        active_t = g_actual_crossfade_duration > 0.0 ? (g_crossfade_elapsed / g_actual_crossfade_duration) : 1.0;
        if (active_t < 0.0) active_t = 0.0;
        if (active_t > 1.0) active_t = 1.0;
        g_last_transition_progress = active_t;

        if (g_automix_mode == 1) {
            // LongBlend (Techno / Club):
            // 1. Dual-deck Master-Sync glide + Real-Time Beatlock PLL (like VirtualDJ Auto-Sync):
            //    Both decks share master_bpm(t), and a gentle proportional phase-lock loop
            //    keeps the incoming kick phase magnetically locked to the outgoing beatgrid (<1ms).
            if (g_automix_beat_sync && g_sync_master_active && g_sync_from_bpm > 40.0 && g_sync_to_bpm > 40.0) {
                double master_bpm = g_sync_from_bpm + (g_sync_to_bpm - g_sync_from_bpm) * active_t;
                double out_ratio = master_bpm / g_sync_from_bpm;
                double in_ratio = master_bpm / g_sync_to_bpm;

                double out_pos = 0.0, out_off = 0.0;
                double in_pos = 0.0, in_off = 0.0;
                {
                    std::lock_guard<std::mutex> lock_out(g_tracks[out_slot].mtx);
                    out_pos = get_audible_position_locked(g_tracks[out_slot]);
                    out_off = g_tracks[out_slot].beat_offset_sec;
                    g_tracks[out_slot].tempo_ratio = out_ratio;
                }
                {
                    std::lock_guard<std::mutex> lock_in(g_tracks[in_slot].mtx);
                    in_pos = get_audible_position_locked(g_tracks[in_slot]);
                    in_off = g_tracks[in_slot].beat_offset_sec;

                    double out_period = 60.0 / g_sync_from_bpm;
                    double in_period = 60.0 / g_sync_to_bpm;
                    double p_out = fmod(out_pos - out_off, out_period) / out_period;
                    if (p_out < 0.0) p_out += 1.0;
                    double p_in = fmod(in_pos - in_off, in_period) / in_period;
                    if (p_in < 0.0) p_in += 1.0;

                    double err = p_out - p_in;
                    if (err > 0.5) err -= 1.0;
                    if (err < -0.5) err += 1.0;
                    // Gentle PLL nudge (+/-2.5% max) pulls beat ticks into exact vertical alignment
                    double nudge = std::max(-0.025, std::min(0.025, err * 0.25));
                    g_tracks[in_slot].tempo_ratio = in_ratio * (1.0 + nudge);
                }
            }

            // 2. True Full-Kill 24dB/oct Linkwitz-Riley Bar-Snapped Bass Swap at t = 0.50!
            //    Bars 1..N/2: incoming bass = 0.0 (FULL KILL), outgoing bass = 1.0 (zero kick clash!)
            //    Bar N/2+1 (t >= 0.50): outgoing bass = 0.0 (FULL KILL), incoming bass = 1.0 (clean drop!)
            if (g_automix_bass_swap) {
                bool swapped = active_t >= 0.50;
                float out_bass = swapped ? 0.0f : 1.0f;
                float in_bass = swapped ? 1.0f : 0.0f;
                float in_mid = active_t < 0.45 ? (float)(0.45 + 0.55 * (active_t / 0.45)) : 1.0f;
                float in_high = active_t < 0.35 ? (float)(0.60 + 0.40 * (active_t / 0.35)) : 1.0f;
                float out_mid = active_t > 0.55 ? (float)(1.0 - 0.50 * ((active_t - 0.55) / 0.45)) : 1.0f;
                float out_high = active_t > 0.65 ? (float)(1.0 - 0.45 * ((active_t - 0.65) / 0.35)) : 1.0f;

                {
                    std::lock_guard<std::mutex> lock_out(g_tracks[out_slot].mtx);
                    g_tracks[out_slot].eq.bass_gain = out_bass;
                    g_tracks[out_slot].eq.mid_gain = out_mid;
                    g_tracks[out_slot].eq.treble_gain = out_high;
                }
                {
                    std::lock_guard<std::mutex> lock_in(g_tracks[in_slot].mtx);
                    g_tracks[in_slot].eq.bass_gain = in_bass;
                    g_tracks[in_slot].eq.mid_gain = in_mid;
                    g_tracks[in_slot].eq.treble_gain = in_high;
                }
            }
        } else if (g_automix_mode == 2) {
            float out_treble = (float)(1.0 - 0.70 * active_t);
            std::lock_guard<std::mutex> lock_out(g_tracks[out_slot].mtx);
            g_tracks[out_slot].eq.treble_gain = out_treble;
        } else if (g_automix_mode == 3) {
            {
                std::lock_guard<std::mutex> lock_out(g_tracks[out_slot].mtx);
                g_tracks[out_slot].eq.treble_gain = (float)(1.0 - 0.80 * active_t);
                g_tracks[out_slot].eq.bass_gain = (float)(1.0 - 0.50 * active_t);
            }
            {
                std::lock_guard<std::mutex> lock_in(g_tracks[in_slot].mtx);
                g_tracks[in_slot].eq.treble_gain = (float)(0.45 + 0.55 * active_t);
            }
        }
    }

    std::vector<float> buf0(frameCount * 2);
    std::vector<float> buf1(frameCount * 2);
    
    get_audio_frames(g_tracks[0], buf0.data(), frameCount, 2, sample_rate);
    get_audio_frames(g_tracks[1], buf1.data(), frameCount, 2, sample_rate);

    std::vector<float> mixed_stereo(frameCount * 2, 0.0f);

    if (g_mixer_state == 1 || g_mixer_state == 3) {
        int out_slot = (g_mixer_state == 1) ? 0 : 1;
        int in_slot  = (g_mixer_state == 1) ? 1 : 0;
        double t = active_t;

        float vol_out = 1.0f;
        float vol_in = 0.0f;
        if (g_automix_mode == 1) {
            // Club DJ fader curve: incoming rises smoothly to full before bass swap,
            // outgoing holds full until bass swap then fades cleanly out.
            vol_in = t < 0.35 ? (float)std::sin((t / 0.35) * M_PI * 0.5) : 1.0f;
            vol_out = t < 0.55 ? 1.0f : (float)std::cos(((t - 0.55) / 0.45) * M_PI * 0.5);
        } else if (g_automix_mode == 2) {
            float c = (float)std::cos(t * M_PI * 0.5);
            vol_out = c * c;
            vol_in = t < 0.35 ? (float)std::sin((t / 0.35) * M_PI * 0.5) : 1.0f;
        } else {
            vol_out = (float)std::cos(t * M_PI * 0.5);
            vol_in = (float)std::sin(t * M_PI * 0.5);
        }

        float prev_vol_out = g_tracks[out_slot].mix_volume;
        float prev_vol_in = g_tracks[in_slot].mix_volume;
        g_tracks[out_slot].mix_volume = vol_out;
        g_tracks[in_slot].mix_volume = vol_in;

        const float* b_out = (out_slot == 0) ? buf0.data() : buf1.data();
        const float* b_in  = (in_slot == 0) ? buf0.data() : buf1.data();
        float inv_frames = frameCount > 1 ? (1.0f / (float)(frameCount - 1)) : 1.0f;
        for (ma_uint32 f = 0; f < frameCount; f++) {
            float alpha = (float)f * inv_frames;
            float vo = prev_vol_out + (vol_out - prev_vol_out) * alpha;
            float vi = prev_vol_in + (vol_in - prev_vol_in) * alpha;
            mixed_stereo[f * 2]     = b_out[f * 2]     * vo + b_in[f * 2]     * vi;
            mixed_stereo[f * 2 + 1] = b_out[f * 2 + 1] * vo + b_in[f * 2 + 1] * vi;
        }

        if (t >= 1.0) {
            {
                std::lock_guard<std::mutex> lock_out(g_tracks[out_slot].mtx);
                g_tracks[out_slot].is_playing = false;
                g_tracks[out_slot].tempo_ratio = 1.0;
                g_tracks[out_slot].pitch_semi = 0.0;
                g_tracks[out_slot].eq.bass_gain = 1.0f;
                g_tracks[out_slot].eq.mid_gain = 1.0f;
                g_tracks[out_slot].eq.treble_gain = 1.0f;
                g_tracks[out_slot].mix_volume = 0.0f;
            }
            {
                std::lock_guard<std::mutex> lock_in(g_tracks[in_slot].mtx);
                g_tracks[in_slot].tempo_ratio = 1.0;
                g_tracks[in_slot].pitch_semi = 0.0;
                g_tracks[in_slot].eq.bass_gain = 1.0f;
                g_tracks[in_slot].eq.mid_gain = 1.0f;
                g_tracks[in_slot].eq.treble_gain = 1.0f;
                g_tracks[in_slot].mix_volume = 1.0f;
            }
            g_transition_start_tempo = 1.0;
            g_sync_master_active = false;
            g_last_transition_progress = 0.0;
            g_mixer_state = (in_slot == 1) ? 2 : 0;
            ENGINE_LOGI("crossfade %d -> %d complete (mixer_state=%d)", out_slot, in_slot, g_mixer_state);
        }
    } else if (g_mixer_state == 0) {
        g_tracks[0].mix_volume = 1.0f;
        g_tracks[1].mix_volume = 0.0f;
        std::memcpy(mixed_stereo.data(), buf0.data(), frameCount * 2 * sizeof(float));
    } else if (g_mixer_state == 2) {
        g_tracks[0].mix_volume = 0.0f;
        g_tracks[1].mix_volume = 1.0f;
        std::memcpy(mixed_stereo.data(), buf1.data(), frameCount * 2 * sizeof(float));
    }

    if (channels == 1) {
        for (ma_uint32 i = 0; i < frameCount; i++) {
            out[i] = (mixed_stereo[i * 2] + mixed_stereo[i * 2 + 1]) * 0.5f;
        }
    } else if (channels == 2) {
        std::memcpy(out, mixed_stereo.data(), frameCount * 2 * sizeof(float));
    } else {
        for (ma_uint32 i = 0; i < frameCount; i++) {
            out[i * channels] = mixed_stereo[i * 2];
            out[i * channels + 1] = mixed_stereo[i * 2 + 1];
            for (int c = 2; c < channels; c++) {
                out[i * channels + c] = 0.0f;
            }
        }
    }
}

int init_audio_engine(int sample_rate, int channels) {
    engine_log_open();
    ENGINE_LOGI("init_audio_engine sample_rate=%d channels=%d", sample_rate, channels);
    if (g_device_initialized) {
        cleanup_audio_engine();
    }
    g_sample_rate = sample_rate;
    g_channels = channels;

    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = channels;
    config.sampleRate = sample_rate;
    config.dataCallback = audio_callback;

    ma_device_id dev_id;
    if (g_device_id_hex != "default") {
        dev_id = hex_to_device_id(g_device_id_hex);
        config.playback.pDeviceID = &dev_id;
    } else {
        config.playback.pDeviceID = NULL;
    }

    if (ma_device_init(NULL, &config, &g_device) != MA_SUCCESS) {
        ENGINE_LOGE("init_audio_engine: ma_device_init FAILED");
        return 0;
    }

    if (g_device.sampleRate > 0) {
        g_sample_rate = g_device.sampleRate;
    }
    if (g_device.playback.channels > 0) {
        g_channels = g_device.playback.channels;
    }

    if (ma_device_start(&g_device) != MA_SUCCESS) {
        ENGINE_LOGE("init_audio_engine: ma_device_start FAILED");
        ma_device_uninit(&g_device);
        return 0;
    }

    g_device_initialized = true;
    ENGINE_LOGI("init_audio_engine OK (actual sr=%d channels=%d)", g_sample_rate, g_channels);
    return 1;
}

void cleanup_audio_engine() {
    if (g_device_initialized) {
        ma_device_stop(&g_device);
        ma_device_uninit(&g_device);
        g_device_initialized = false;
    }
    for (int i = 0; i < 2; i++) {
        std::lock_guard<std::mutex> lock(g_tracks[i].mtx);
        if (g_tracks[i].has_decoder && g_tracks[i].decoder) {
            ma_decoder_uninit(g_tracks[i].decoder);
            delete g_tracks[i].decoder;
            g_tracks[i].decoder = nullptr;
            g_tracks[i].has_decoder = false;
        }
    }
}

static void build_deck_rgb_waveform(
    const char* file_path,
    std::vector<float>& out_low,
    std::vector<float>& out_mid,
    std::vector<float>& out_high,
    double bin_sec
) {
    out_low.clear();
    out_mid.clear();
    out_high.clear();

    ma_decoder dec;
    if (init_decoder_fixed(file_path, &dec) != MA_SUCCESS) {
        return;
    }

    int sr = (int)dec.outputSampleRate;
    int ch = (int)dec.outputChannels;
    if (sr <= 0 || ch <= 0) {
        ma_decoder_uninit(&dec);
        return;
    }

    int bin_frames = std::max(1, (int)(sr * bin_sec));
    std::vector<float> buf(bin_frames * ch);
    float alpha_lp = (float)exp(-2.0 * M_PI * 260.0 / (double)sr);
    float alpha_hp = (float)exp(-2.0 * M_PI * 3200.0 / (double)sr);
    float lp_s = 0.0f;
    float hp_s = 0.0f;
    float hp_prev = 0.0f;

    float max_l = 1e-4f, max_m = 1e-4f, max_h = 1e-4f;
    while (true) {
        ma_uint64 read_frames = 0;
        ma_decoder_read_pcm_frames(&dec, buf.data(), bin_frames, &read_frames);
        if (read_frames == 0) break;

        double sl = 0.0, sm = 0.0, sh = 0.0;
        for (ma_uint64 i = 0; i < read_frames; i++) {
            float mono = 0.0f;
            for (int c = 0; c < ch; c++) mono += buf[i * ch + c];
            mono /= (float)ch;

            lp_s = lp_s + (1.0f - alpha_lp) * (mono - lp_s);
            float low = lp_s;
            hp_s = alpha_hp * (hp_s + mono - hp_prev);
            hp_prev = mono;
            float high = hp_s;
            float mid = mono - low - high;

            sl += (double)low * (double)low;
            sm += (double)mid * (double)mid;
            sh += (double)high * (double)high;
        }
        float rl = (float)sqrt(sl / (double)read_frames);
        float rm = (float)sqrt(sm / (double)read_frames);
        float rh = (float)sqrt(sh / (double)read_frames);
        if (rl > max_l) max_l = rl;
        if (rm > max_m) max_m = rm;
        if (rh > max_h) max_h = rh;
        out_low.push_back(rl);
        out_mid.push_back(rm);
        out_high.push_back(rh);
    }

    ma_decoder_uninit(&dec);

    // Normalize using 98th percentile per band (keeps punchy transients & clear breakdowns
    // instead of squashing loud techno into a flat brick ceiling).
    auto norm_band = [](std::vector<float>& v) {
        if (v.empty()) return;
        std::vector<float> tmp = v;
        size_t p_idx = std::min(tmp.size() - 1, (size_t)(tmp.size() * 0.98));
        std::nth_element(tmp.begin(), tmp.begin() + p_idx, tmp.end());
        float ref = std::max(tmp[p_idx], 1e-4f);
        for (float& x : v) {
            x = std::min(1.0f, x / ref);
        }
    };
    norm_band(out_low);
    norm_band(out_mid);
    norm_band(out_high);
}

// Per-beat structural phrase, drop, and post-Drop-1 breakdown detector.
// Finds:
//   - true 4-bar (16-beat) square downbeat via Foote checkerboard novelty
//   - first kick drop (`out_drop_in_sec`)
//   - DJ mix target (`out_outro_phrase_sec`): prefers Drop 2 right after the first
//     post-Drop-1 breakdown ("яма" / затишье) so the incoming track enters during the
//     breakdown and lands its Drop 1 right on Drop 2 with a clean bass swap.
static void detect_phrase_structure(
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
) {
    out_drop_in_sec = 0.0;
    out_outro_phrase_sec = duration > 20.0 ? duration * 0.72 : duration * 0.7;
    out_refined_offset = beat_offset_sec;

    if (wf_low.size() < 40 || bpm < 50.0 || bin_sec <= 0.0 || duration < 30.0) {
        return;
    }

    double beat_sec = 60.0 / bpm;

    // 0. Refine beat_offset_sec directly from low-band kick transients on the high-res waveform
    //    so beatgrid lines sit dead-center on actual kick attacks (even for legacy DB tracks).
    if (bin_sec > 0.0 && bin_sec <= 0.025 && wf_low.size() > 200) {
        int phase_bins = std::max(16, (int)std::round(beat_sec / bin_sec));
        std::vector<double> phase_hist(phase_bins, 0.0);
        size_t start_i = std::min(wf_low.size() - 1, (size_t)(wf_low.size() * 0.12));
        size_t end_i = std::min(wf_low.size() - 1, (size_t)(wf_low.size() * 0.85));
        for (size_t i = std::max<size_t>(1, start_i); i < end_i; i++) {
            float diff = wf_low[i] - wf_low[i - 1];
            if (diff > 0.0f) {
                double t = (double)i * bin_sec;
                double frac = fmod(t, beat_sec) / beat_sec;
                if (frac < 0.0) frac += 1.0;
                int pb = (int)(frac * phase_bins) % phase_bins;
                phase_hist[pb] += (double)diff;
            }
        }
        int best_pb = 0;
        for (int p = 1; p < phase_bins; p++) {
            if (phase_hist[p] > phase_hist[best_pb]) best_pb = p;
        }
        if (phase_hist[best_pb] > 0.0) {
            out_refined_offset = ((double)best_pb / (double)phase_bins) * beat_sec;
            beat_offset_sec = out_refined_offset;
        }
    }

    int num_beats = (int)std::floor((duration - beat_offset_sec) / beat_sec);
    if (num_beats < 48) {
        return;
    }

    // 1. Sample per-beat (kick, mid, high) energy vectors
    std::vector<float> b_low(num_beats, 0.0f);
    std::vector<float> b_mid(num_beats, 0.0f);
    std::vector<float> b_high(num_beats, 0.0f);
    for (int b = 0; b < num_beats; b++) {
        double t0 = beat_offset_sec + b * beat_sec;
        double t1 = t0 + beat_sec;
        int i0 = std::max(0, (int)std::floor(t0 / bin_sec));
        int i1 = std::min((int)wf_low.size() - 1, (int)std::ceil(t1 / bin_sec));
        if (i1 < i0) continue;
        float sl = 0.0f, sm = 0.0f, sh = 0.0f;
        int cnt = 0;
        for (int i = i0; i <= i1; i++) {
            sl += wf_low[i];
            sm += wf_mid[i];
            sh += wf_high[i];
            cnt++;
        }
        if (cnt > 0) {
            b_low[b] = sl / cnt;
            b_mid[b] = sm / cnt;
            b_high[b] = sh / cnt;
        }
    }

    // 2. Foote checkerboard novelty (8 beats before vs 8 beats after) -> peaks on square boundaries
    std::vector<double> novelty(num_beats, 0.0);
    const int win = 8;
    for (int b = win; b + win < num_beats; b++) {
        double l_pre = 0, m_pre = 0, h_pre = 0;
        double l_post = 0, m_post = 0, h_post = 0;
        for (int k = 1; k <= win; k++) {
            l_pre += b_low[b - k]; m_pre += b_mid[b - k]; h_pre += b_high[b - k];
            l_post += b_low[b + k - 1]; m_post += b_mid[b + k - 1]; h_post += b_high[b + k - 1];
        }
        double dl = (l_post - l_pre) / win;
        double dm = (m_post - m_pre) / win;
        double dh = (h_post - h_pre) / win;
        novelty[b] = fabs(dl) * 2.0 + fabs(dm) * 1.0 + fabs(dh) * 0.9;
    }

    // 3. Fold novelty modulo 16 beats (4-bar square) to find true downbeat phase
    double phase_sum[16] = {0};
    for (int b = win; b + win < num_beats; b++) {
        phase_sum[b % 16] += novelty[b];
    }
    int square_phase = 0;
    for (int p = 1; p < 16; p++) {
        if (phase_sum[p] > phase_sum[square_phase]) {
            square_phase = p;
        }
    }

    auto avg_low = [&](int start_b, int count) -> double {
        double s = 0.0;
        int c = 0;
        for (int k = 0; k < count && (start_b + k) < num_beats; k++) {
            if (start_b + k >= 0) {
                s += b_low[start_b + k];
                c++;
            }
        }
        return c > 0 ? s / c : 0.0;
    };

    // 75th percentile kick energy across the track (representative full-kick level)
    std::vector<float> sorted_low = b_low;
    std::sort(sorted_low.begin(), sorted_low.end());
    float kick_p75 = sorted_low[(size_t)(sorted_low.size() * 0.75)];
    if (kick_p75 < 0.05f) kick_p75 = 0.05f;

    // 4. Find first kick drop (`drop_in_sec`) snapped to a 16-beat square boundary (within first 38% / 100s)
    int max_drop_beat = std::min(num_beats - 32, (int)(std::min(100.0, duration * 0.38) / beat_sec));
    int drop1_beat = square_phase;
    bool starts_with_kick = avg_low(0, std::min(16, num_beats)) >= kick_p75 * 0.62;

    if (!starts_with_kick) {
        for (int b = square_phase; b <= max_drop_beat; b += 16) {
            if (b < 8 || b + 16 >= num_beats) continue;
            if (avg_low(b, 12) >= kick_p75 * 0.65) {
                drop1_beat = b;
                out_drop_in_sec = beat_offset_sec + b * beat_sec;
                break;
            }
        }
    } else {
        drop1_beat = square_phase;
        out_drop_in_sec = 0.0;
    }

    // 5. Find the FIRST post-Drop-1 breakdown ("яма" / затишье) and the Drop 2 right after it!
    // Scan after Drop 1 has played at least 32 beats (8 bars) and at least 26% of duration,
    // up to 78% of duration.
    int min_bd_beat = std::max(drop1_beat + 32, (int)(num_beats * 0.26));
    int max_bd_beat = (int)(num_beats * 0.78);
    int breakdown_beat = -1;
    for (int b = square_phase; b <= max_bd_beat; b += 16) {
        if (b < min_bd_beat || b + 16 >= num_beats) continue;
        double pre_kick = avg_low(b - 16, 16);
        double cur_kick = avg_low(b, 12);
        // Clear breakdown: strong kick before this square, and kick drops sharply here
        bool is_kick_hole = (pre_kick >= kick_p75 * 0.58) && (cur_kick <= kick_p75 * 0.48);
        bool is_sharp_dip = (pre_kick >= kick_p75 * 0.62) && (cur_kick <= pre_kick * 0.58);
        if (is_kick_hole || is_sharp_dip) {
            breakdown_beat = b;
            break;
        }
    }

    if (breakdown_beat > 0) {
        // Scan forward up to 80 beats (20 bars) from breakdown start for Drop 2 (kick return)
        int drop2_beat = -1;
        int max_d2 = std::min(num_beats - 16, breakdown_beat + 80);
        for (int b = breakdown_beat + 16; b <= max_d2; b += 16) {
            if (avg_low(b, 12) >= kick_p75 * 0.65) {
                drop2_beat = b;
                break;
            }
        }
        if (drop2_beat > 0) {
            // Perfect DJ cue: transition midpoint (bass swap & incoming Drop 1) lands RIGHT on Drop 2,
            // so Track 2 enters during the breakdown ("яма") and builds directly into the double drop!
            out_outro_phrase_sec = beat_offset_sec + drop2_beat * beat_sec;
            return;
        } else {
            // Breakdown leads straight to outro: enter at breakdown start, swap 16 beats later
            int target_b = std::min(num_beats - 16, breakdown_beat + 16);
            out_outro_phrase_sec = beat_offset_sec + target_b * beat_sec;
            return;
        }
    }

    // 6. Fallback for minimal/hypnotic tracks without a deep breakdown:
    // find strongest 16-beat energy strip-down in [55% .. 85%] of duration.
    int min_out_beat = (int)(num_beats * 0.55);
    int max_out_beat = (int)(num_beats * 0.85);
    int best_out_beat = -1;
    double best_out_score = -1.0;

    for (int b = square_phase; b <= max_out_beat; b += 16) {
        if (b < min_out_beat || b + 16 >= num_beats) continue;
        double pre_e = 0.0, post_e = 0.0;
        for (int k = 1; k <= 16 && (b - k) >= 0; k++) {
            pre_e += b_low[b - k] + b_mid[b - k] + b_high[b - k];
        }
        for (int k = 0; k < 16 && (b + k) < num_beats; k++) {
            post_e += b_low[b + k] + b_mid[b + k] + b_high[b + k];
        }
        double drop_down = std::max(0.0, (pre_e - post_e) / 16.0);
        double score = drop_down * 2.0 + novelty[b];
        if (score > best_out_score) {
            best_out_score = score;
            best_out_beat = b;
        }
    }

    if (best_out_beat > 0) {
        out_outro_phrase_sec = beat_offset_sec + best_out_beat * beat_sec;
    } else {
        int target_b = (int)(num_beats * 0.72);
        int snapped_b = square_phase + ((target_b - square_phase) / 16) * 16;
        out_outro_phrase_sec = beat_offset_sec + std::max(16, snapped_b) * beat_sec;
    }
}

int load_track(int slot, const char* file_path) {
    ENGINE_LOGI("load_track slot=%d path=%s", slot, file_path);
    engine_log_open();
    if (slot < 0 || slot > 1) return 0;

    ma_decoder* new_decoder = new ma_decoder();
    if (init_decoder_fixed(file_path, new_decoder) != MA_SUCCESS) {
        ENGINE_LOGE("load_track: decoder init FAILED slot=%d path=%s", slot, file_path);
        delete new_decoder;
        return 0;
    }

    double duration = 0.0;
    ma_uint64 total_frames = 0;
    if (ma_decoder_get_length_in_pcm_frames(new_decoder, &total_frames) == MA_SUCCESS && new_decoder->outputSampleRate > 0) {
        duration = (double)total_frames / new_decoder->outputSampleRate;
    }

    TrackState& ts = g_tracks[slot];
    std::vector<float> rgb_low, rgb_mid, rgb_high;
    build_deck_rgb_waveform(file_path, rgb_low, rgb_mid, rgb_high, 0.005);

    std::lock_guard<std::mutex> lock(ts.mtx);
    if (ts.has_decoder && ts.decoder) {
        ma_decoder_uninit(ts.decoder);
        delete ts.decoder;
        ts.decoder = nullptr;
        ts.has_decoder = false;
    }

    ts.decoder = new_decoder;
    ts.has_decoder = true;
    ts.duration = duration;

    ts.stretch.presetDefault(2, g_sample_rate);
    ts.stretch_initialized = true;
    ts.is_playing = false;
    ts.seek_position = -1.0;
    ts.tempo_ratio = 1.0;
    ts.pitch_semi = 0.0;
    ts.recent_samples.assign(1024, 0.0f);
    ts.recent_ptr = 0;
    ts.eq.bass_gain = 1.0f;
    ts.eq.mid_gain = 1.0f;
    ts.eq.treble_gain = 1.0f;
    ts.eq.configure((float)g_sample_rate);
    ts.eq.reset();
    ts.wf_low = std::move(rgb_low);
    ts.wf_mid = std::move(rgb_mid);
    ts.wf_high = std::move(rgb_high);
    ts.wf_bin_sec = 0.005;
    ts.drop_in_sec = 0.0;
    ts.outro_phrase_sec = duration > 20.0 ? duration * 0.78 : duration * 0.7;
    ts.is_preloaded = false;
    ts.beat_offset_sec = 0.0;
    ts.loudness_db = -14.0;
    ts.gain_comp = 1.0f;
    for (int b = 0; b < 10; b++) {
        ts.eq10[b].reset();
        ts.eq10[b].init_peaking((float)g_sample_rate, EQ_FREQS[b], 1.414f, ts.eq10_gains[b]);
    }
    ts.limiter.reset();
    ts.reverb.reset();
    ts.bass_enhancer.reset();
    ts.exciter.reset();

    ts.bpm = 120.0;
    ts.key = "8A";
    ts.waveform.clear();

    ENGINE_LOGI("load_track OK slot=%d duration=%.3fs bpm=%.1f key=%s waveform=%zu",
                slot, ts.duration, ts.bpm, ts.key.c_str(), ts.waveform.size());

    return 1;
}

TrackMetadataC get_track_metadata(int slot) {
    TrackMetadataC meta = {0.0, 120.0, "8A", NULL, 0};
    if (slot < 0 || slot > 1) return meta;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    if (!ts.has_decoder || !ts.decoder) return meta;
    
    meta.durationSec = ts.duration;
    meta.bpm = ts.bpm;
    meta.keySignature = strdup(ts.key.c_str());
    if (!ts.waveform.empty()) {
        meta.waveformSize = ts.waveform.size();
        meta.waveformData = (float*)malloc(ts.waveform.size() * sizeof(float));
        memcpy(meta.waveformData, ts.waveform.data(), ts.waveform.size() * sizeof(float));
    }
    return meta;
}

void set_track_metadata(int slot, double duration, double bpm, const char* key, const float* waveform, int waveform_size) {
    if (slot < 0 || slot > 1) return;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    ts.duration = duration;
    ts.bpm = std::round(bpm);
    if (key) {
        ts.key = key;
    }
    if (waveform && waveform_size > 0) {
        ts.waveform.assign(waveform, waveform + waveform_size);
    }
    ENGINE_LOGI("set_track_metadata OK slot=%d duration=%.3fs bpm=%.1f key=%s waveform=%zu",
                slot, ts.duration, ts.bpm, ts.key.c_str(), ts.waveform.size());
}

void set_track_eq(int slot, float bass, float mid, float treble) {
    if (slot < 0 || slot > 1) return;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    ts.eq.bass_gain = powf(10.0f, bass / 20.0f);
    ts.eq.mid_gain = powf(10.0f, mid / 20.0f);
    ts.eq.treble_gain = powf(10.0f, treble / 20.0f);
    ENGINE_LOGI("set_track_eq slot=%d bass=%.2fdB(%.2f) mid=%.2fdB(%.2f) treble=%.2fdB(%.2f)",
                slot, bass, ts.eq.bass_gain, mid, ts.eq.mid_gain, treble, ts.eq.treble_gain);
}

void set_track_eq10(int slot, const float* bands) {
    if (slot < 0 || slot > 1) return;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    for (int b = 0; b < 10; b++) {
        ts.eq10_gains[b] = bands[b];
        ts.eq10[b].init_peaking((float)g_sample_rate, EQ_FREQS[b], 1.414f, bands[b]);
    }
    ENGINE_LOGI("set_track_eq10 slot=%d", slot);
}

void set_track_dsp(int slot, float limiter_boost, float stereo_width, float reverb_mix, float bass_boost, float treble_exciter) {
    if (slot < 0 || slot > 1) return;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    ts.limiter.boost_db = limiter_boost;
    ts.stereo_width = stereo_width;
    ts.reverb.mix = reverb_mix;
    ts.bass_enhancer.amount = bass_boost;
    ts.exciter.amount = treble_exciter;
    ENGINE_LOGI("set_track_dsp slot=%d limiter=%.1fdB width=%.2f reverb=%.2f bass=%.2f exciter=%.2f",
                slot, limiter_boost, stereo_width, reverb_mix, bass_boost, treble_exciter);
}

int get_track_spectrum(int slot, float* out_buffer, int max_size) {
    if (slot < 0 || slot > 1 || max_size <= 0) return 0;
    TrackState& ts = g_tracks[slot];
    static thread_local std::vector<float> samples(1024, 0.0f);
    {
        std::lock_guard<std::mutex> lock(ts.mtx);
        if (!ts.has_decoder || !ts.decoder || !ts.is_playing || ts.recent_samples.size() != 1024) {
            memset(out_buffer, 0, max_size * sizeof(float));
            return 0;
        }
        int ptr = ts.recent_ptr;
        for (int i = 0; i < 1024; i++) {
            samples[i] = ts.recent_samples[(ptr + i) % 1024];
        }
    }

    static thread_local std::vector<std::complex<double>> fft_in(1024);
    for (int i = 0; i < 1024; i++) {
        double w = 0.5 * (1.0 - cos(2.0 * M_PI * i / 1023.0));
        fft_in[i] = std::complex<double>(samples[i] * w, 0.0);
    }

    fft(fft_in);

    double f_min = 35.0;
    double f_max = 18000.0;
    double sr = (g_sample_rate > 0) ? (double)g_sample_rate : 44100.0;
    double hz_per_bin = sr / 1024.0;

    for (int i = 0; i < max_size; i++) {
        double f_start = f_min * pow(f_max / f_min, (double)i / (double)max_size);
        double f_end = f_min * pow(f_max / f_min, (double)(i + 1) / (double)max_size);

        int b_start = (int)(f_start / hz_per_bin);
        int b_end = (int)(f_end / hz_per_bin);
        if (b_start < 1) b_start = 1;
        if (b_end <= b_start) b_end = b_start + 1;
        if (b_end > 512) b_end = 512;

        double max_mag = 0.0;
        for (int b = b_start; b < b_end; b++) {
            double mag = std::abs(fft_in[b]);
            if (mag > max_mag) max_mag = mag;
        }

        // High frequency tilt: compensate for natural 1/f music rolloff
        double tilt = 1.0 + 2.4 * ((double)i / (double)max_size);
        double scaled = max_mag * 0.06 * tilt;

        // Dynamic range power-law curve (brings out medium details without clipping)
        double compressed = pow(std::max(0.0, scaled), 0.68);
        if (compressed > 1.0) compressed = 1.0;
        out_buffer[i] = (float)compressed;
    }
    return max_size;
}

void play_track(int slot) {
    ENGINE_LOGI("play_track slot=%d", slot);
    if (slot < 0 || slot > 1) return;
    if (!g_device_initialized) {
        ENGINE_LOGW("play_track: device not initialized, attempting init...");
        init_audio_engine(g_sample_rate > 0 ? g_sample_rate : 44100, 2);
    }

    int other = 1 - slot;
    bool other_playing = false;
    {
        std::lock_guard<std::mutex> lock_other(g_tracks[other].mtx);
        other_playing = g_tracks[other].is_playing;
    }

    std::lock_guard<std::mutex> lock(g_tracks[slot].mtx);
    if (g_tracks[slot].has_decoder && g_tracks[slot].decoder) {
        g_tracks[slot].is_playing = true;
        g_tracks[slot].tempo_ratio = 1.0;
        g_tracks[slot].pitch_semi = 0.0;
        g_tracks[slot].eq.bass_gain = 1.0f;
        g_tracks[slot].eq.mid_gain = 1.0f;
        g_tracks[slot].eq.treble_gain = 1.0f;

        if (g_automix_enabled && other_playing) {
            g_crossfade_elapsed = 0.0;
            g_actual_crossfade_duration = g_crossfade_duration;
            g_transition_start_tempo = 1.0;
            g_mixer_state = (slot == 1) ? 1 : 3;
            ENGINE_LOGI("play_track: START CROSSFADE %d -> %d duration=%.1fs mode=%d", other, slot, g_actual_crossfade_duration, g_automix_mode);
        } else {
            {
                std::lock_guard<std::mutex> lock_other(g_tracks[other].mtx);
                g_tracks[other].is_playing = false;
                g_tracks[other].eq.bass_gain = 1.0f;
                g_tracks[other].eq.mid_gain = 1.0f;
                g_tracks[other].eq.treble_gain = 1.0f;
            }
            g_mixer_state = (slot == 0) ? 0 : 2;
            ENGINE_LOGI("play_track: playing=true slot=%d mixer_state=%d", slot, g_mixer_state);
        }
    } else {
        ENGINE_LOGW("play_track: нет декодера на slot=%d", slot);
    }
}

void pause_track(int slot) {
    ENGINE_LOGI("pause_track slot=%d", slot);
    if (slot < 0 || slot > 1) return;
    std::lock_guard<std::mutex> lock(g_tracks[slot].mtx);
    g_tracks[slot].is_playing = false;
}

void seek_track(int slot, double position_sec) {
    ENGINE_LOGI("seek_track slot=%d pos=%.3fs", slot, position_sec);
    if (slot < 0 || slot > 1) return;
    std::lock_guard<std::mutex> lock(g_tracks[slot].mtx);
    g_tracks[slot].seek_position = position_sec;
}

void set_track_volume(int slot, float volume) {
    if (slot < 0 || slot > 1) return;
    std::lock_guard<std::mutex> lock(g_tracks[slot].mtx);
    g_tracks[slot].volume = volume;
}

void set_track_tempo(int slot, double tempo_ratio) {
    ENGINE_LOGI("set_track_tempo slot=%d ratio=%.3f", slot, tempo_ratio);
    if (slot < 0 || slot > 1) return;
    std::lock_guard<std::mutex> lock(g_tracks[slot].mtx);
    g_tracks[slot].tempo_ratio = tempo_ratio;
}

void set_track_pitch(int slot, double pitch_semi) {
    ENGINE_LOGI("set_track_pitch slot=%d semi=%.1f", slot, pitch_semi);
    if (slot < 0 || slot > 1) return;
    std::lock_guard<std::mutex> lock(g_tracks[slot].mtx);
    g_tracks[slot].pitch_semi = pitch_semi;
}

double get_track_position(int slot) {
    if (slot < 0 || slot > 1) return 0.0;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    if (!ts.has_decoder || !ts.decoder) return 0.0;
    ma_uint64 current_frame = 0;
    ma_decoder_get_cursor_in_pcm_frames(ts.decoder, &current_frame);
    if (ts.decoder->outputSampleRate == 0) return 0.0;
    return (double)current_frame / ts.decoder->outputSampleRate;
}

int is_track_playing(int slot) {
    if (slot < 0 || slot > 1) return 0;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    return ts.is_playing ? 1 : 0;
}

int get_mixer_state() {
    return g_mixer_state;
}

void set_automix_enabled(int enabled) {
    g_automix_enabled = enabled ? true : false;
    ENGINE_LOGI("set_automix_enabled=%d (mixer_state=%d crossfade=%.1fs)",
                enabled ? 1 : 0, g_mixer_state, g_crossfade_duration);
}

void set_crossfade_duration(double duration_sec) {
    if (duration_sec < 1.0) duration_sec = 1.0;
    if (duration_sec > 30.0) duration_sec = 30.0;
    g_crossfade_duration = duration_sec;
    ENGINE_LOGI("set_crossfade_duration=%.1fs", duration_sec);
}

void set_automix_profile(int mode, double duration_sec, int beat_sync, int bass_swap) {
    if (mode < 0 || mode > 3) mode = 0;
    if (duration_sec < 1.0) duration_sec = 1.0;
    if (duration_sec > 30.0) duration_sec = 30.0;
    g_automix_mode = mode;
    g_crossfade_duration = duration_sec;
    g_automix_beat_sync = beat_sync != 0;
    g_automix_bass_swap = bass_swap != 0;
    ENGINE_LOGI("set_automix_profile mode=%d duration=%.1fs beat_sync=%d bass_swap=%d",
                mode, duration_sec, beat_sync, bass_swap);
}

void set_track_mix_info(int slot, double bpm, double beat_offset_sec, double loudness_db) {
    if (slot < 0 || slot > 1) return;
    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    if (bpm >= 40.0 && bpm <= 250.0) {
        ts.bpm = bpm;
    }
    ts.beat_offset_sec = beat_offset_sec >= 0.0 ? beat_offset_sec : 0.0;
    ts.loudness_db = loudness_db;
    // Target -14 dB integrated active RMS, clamped to [-6 dB, +6 dB]
    double diff_db = -14.0 - loudness_db;
    if (diff_db < -6.0) diff_db = -6.0;
    if (diff_db > 6.0) diff_db = 6.0;
    ts.gain_comp = powf(10.0f, (float)(diff_db / 20.0));
    if (!ts.wf_low.empty() && ts.duration > 30.0) {
        double drop_in = 0.0, outro_phrase = ts.duration * 0.78, ref_off = ts.beat_offset_sec;
        detect_phrase_structure(
            ts.wf_low, ts.wf_mid, ts.wf_high, ts.wf_bin_sec,
            ts.duration, ts.bpm, ts.beat_offset_sec,
            drop_in, outro_phrase, ref_off
        );
        ts.drop_in_sec = drop_in;
        ts.outro_phrase_sec = outro_phrase;
        ts.beat_offset_sec = ref_off;
    }
    ENGINE_LOGI("set_track_mix_info slot=%d bpm=%.1f beat_off=%.3fs drop_in=%.1fs outro=%.1fs loudness=%.1fdB",
                slot, ts.bpm, ts.beat_offset_sec, ts.drop_in_sec, ts.outro_phrase_sec, ts.loudness_db);
}

// Lock-free background preloader: decodes file, builds 50ms RGB waveform, and computes
// phrase/drop structure completely OUTSIDE the audio mutex, then swaps pointers in microseconds!
int preload_track(int slot, const char* file_path, double bpm, double beat_offset_sec, double loudness_db) {
    if (slot < 0 || slot > 1 || !file_path) return 0;

    ma_decoder* new_decoder = new ma_decoder();
    if (init_decoder_fixed(file_path, new_decoder) != MA_SUCCESS) {
        delete new_decoder;
        return 0;
    }
    double duration = compute_decoder_duration(new_decoder);

    std::vector<float> rgb_low, rgb_mid, rgb_high;
    build_deck_rgb_waveform(file_path, rgb_low, rgb_mid, rgb_high, 0.005);

    double clean_bpm = (bpm >= 40.0 && bpm <= 250.0) ? bpm : 120.0;
    double clean_off = beat_offset_sec >= 0.0 ? beat_offset_sec : 0.0;
    double drop_in = 0.0;
    double outro_phrase = duration > 20.0 ? duration * 0.72 : duration * 0.7;
    double ref_off = clean_off;
    detect_phrase_structure(
        rgb_low, rgb_mid, rgb_high, 0.005, duration, clean_bpm, clean_off,
        drop_in, outro_phrase, ref_off
    );

    double diff_db = -14.0 - loudness_db;
    if (diff_db < -6.0) diff_db = -6.0;
    if (diff_db > 6.0) diff_db = 6.0;
    float gain_comp = powf(10.0f, (float)(diff_db / 20.0));

    ma_decoder* old_decoder = nullptr;
    {
        TrackState& ts = g_tracks[slot];
        std::lock_guard<std::mutex> lock(ts.mtx);
        if (ts.is_playing) {
            // Safety guard: never clobber a currently playing deck!
            ma_decoder_uninit(new_decoder);
            delete new_decoder;
            return 0;
        }
        if (ts.has_decoder && ts.decoder) {
            old_decoder = ts.decoder;
        }
        ts.decoder = new_decoder;
        ts.has_decoder = true;
        ts.duration = duration;
        ts.stretch.presetDefault(2, g_sample_rate);
        ts.stretch_initialized = true;
        ts.is_playing = false;
        ts.is_preloaded = true;
        ts.seek_position = -1.0;
        ts.tempo_ratio = 1.0;
        ts.pitch_semi = 0.0;
        ts.bpm = clean_bpm;
        ts.beat_offset_sec = ref_off;
        ts.loudness_db = loudness_db;
        ts.gain_comp = gain_comp;
        ts.drop_in_sec = drop_in;
        ts.outro_phrase_sec = outro_phrase;
        ts.wf_low = std::move(rgb_low);
        ts.wf_mid = std::move(rgb_mid);
        ts.wf_high = std::move(rgb_high);
        ts.wf_bin_sec = 0.005;
        ts.eq.bass_gain = 1.0f;
        ts.eq.mid_gain = 1.0f;
        ts.eq.treble_gain = 1.0f;
        ts.eq.configure((float)g_sample_rate);
        ts.eq.reset();
        ts.recent_samples.assign(1024, 0.0f);
        ts.recent_ptr = 0;
        for (int b = 0; b < 10; b++) {
            ts.eq10[b].reset();
            ts.eq10[b].init_peaking((float)g_sample_rate, EQ_FREQS[b], 1.414f, ts.eq10_gains[b]);
        }
        ts.limiter.reset();
        ts.reverb.reset();
        ts.bass_enhancer.reset();
        ts.exciter.reset();
    }

    if (old_decoder) {
        ma_decoder_uninit(old_decoder);
        delete old_decoder;
    }

    ENGINE_LOGI("preload_track OK slot=%d dur=%.1fs bpm=%.1f drop_in=%.1fs outro=%.1fs",
                slot, duration, clean_bpm, drop_in, outro_phrase);
    return 1;
}

void set_automix_bars(int bars) {
    if (bars < 2) bars = 2;
    if (bars > 32) bars = 32;
    g_automix_bars = bars;
    ENGINE_LOGI("set_automix_bars=%d", bars);
}

void start_smart_transition(int from_slot, int to_slot, double target_in_sec) {
    if (from_slot < 0 || from_slot > 1 || to_slot < 0 || to_slot > 1 || from_slot == to_slot) return;
    if (!g_device_initialized) {
        init_audio_engine(g_sample_rate > 0 ? g_sample_rate : 44100, 2);
    }

    std::lock_guard<std::mutex> lk(g_pending_mtx);
    g_pending_transition.armed = true;
    g_pending_transition.from_slot = from_slot;
    g_pending_transition.to_slot = to_slot;
    g_pending_transition.target_in_sec = target_in_sec >= 0.0 ? target_in_sec : 0.0;
    ENGINE_LOGI("start_smart_transition ARMED %d -> %d target_in=%.2fs bars=%d mode=%d",
                from_slot, to_slot, g_pending_transition.target_in_sec, g_automix_bars, g_automix_mode);
}

DeckLiveStateC get_deck_live_state(int slot) {
    DeckLiveStateC st;
    memset(&st, 0, sizeof(st));
    st.bpm = 120.0;
    st.effectiveBpm = 120.0;
    st.tempoRatio = 1.0;
    st.eqBass = 1.0f;
    st.eqMid = 1.0f;
    st.eqTreble = 1.0f;
    st.mixerState = g_mixer_state;
    st.transitionProgress = g_last_transition_progress;
    st.transitionBars = g_automix_bars;
    st.transitionMode = g_automix_mode;
    if (slot < 0 || slot > 1) return st;

    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    st.durationSec = ts.duration;
    st.bpm = ts.bpm;
    st.tempoRatio = ts.tempo_ratio;
    st.effectiveBpm = ts.bpm * ts.tempo_ratio;
    st.beatOffsetSec = ts.beat_offset_sec;
    st.eqBass = ts.eq.cur_bass;
    st.eqMid = ts.eq.cur_mid;
    st.eqTreble = ts.eq.cur_treble;
    st.mixVolume = ts.mix_volume;
    st.isPlaying = ts.is_playing ? 1 : 0;
    st.dropInSec = ts.drop_in_sec;
    st.outroPhraseSec = ts.outro_phrase_sec;
    st.isPreloaded = ts.is_preloaded ? 1 : 0;
    if (ts.has_decoder && ts.decoder && ts.decoder->outputSampleRate > 0) {
        st.positionSec = get_audible_position_locked(ts);
    }
    return st;
}

int get_deck_waveform_window(
    int slot,
    double center_sec,
    double window_sec,
    float* out_low,
    float* out_mid,
    float* out_high,
    int num_bins
) {
    if (slot < 0 || slot > 1 || num_bins <= 0 || !out_low || !out_mid || !out_high) return 0;
    memset(out_low, 0, sizeof(float) * num_bins);
    memset(out_mid, 0, sizeof(float) * num_bins);
    memset(out_high, 0, sizeof(float) * num_bins);

    TrackState& ts = g_tracks[slot];
    std::lock_guard<std::mutex> lock(ts.mtx);
    size_t n = ts.wf_low.size();
    if (n == 0 || ts.wf_bin_sec <= 0.0 || window_sec <= 0.0) return 0;

    double start_sec = center_sec - window_sec * 0.5;
    double step_sec = window_sec / (double)num_bins;
    double inv_bin = 1.0 / ts.wf_bin_sec;

    // Anti-aliased box-filter integration over each output bin's time span [t0, t1]
    // so peaks never shimmer or throb while scrolling at 60 FPS.
    for (int i = 0; i < num_bins; i++) {
        double t0 = start_sec + i * step_sec;
        double t1 = t0 + step_sec;
        if (t1 <= 0.0) continue;
        if (t0 < 0.0) t0 = 0.0;

        double f0 = t0 * inv_bin;
        double f1 = t1 * inv_bin;
        int i0 = (int)std::floor(f0);
        int i1 = (int)std::floor(f1);
        if (i0 < 0) i0 = 0;
        if ((size_t)i0 >= n) continue;
        if ((size_t)i1 >= n) i1 = (int)n - 1;

        double w_sum = 0.0;
        double sl = 0.0, sm = 0.0, sh = 0.0;
        for (int k = i0; k <= i1; k++) {
            double seg_lo = std::max(f0, (double)k);
            double seg_hi = std::min(f1, (double)(k + 1));
            double w = seg_hi - seg_lo;
            if (w > 0.0) {
                sl += ts.wf_low[k] * w;
                sm += ts.wf_mid[k] * w;
                sh += ts.wf_high[k] * w;
                w_sum += w;
            }
        }
        if (w_sum > 1e-6) {
            out_low[i] = (float)(sl / w_sum);
            out_mid[i] = (float)(sm / w_sum);
            out_high[i] = (float)(sh / w_sum);
        }
    }

    // Light 3-tap spatial smoothing [0.25, 0.5, 0.25] removes sub-pixel jaggedness
    if (num_bins >= 3) {
        auto smooth3 = [num_bins](float* arr) {
            float prev = arr[0];
            for (int i = 1; i + 1 < num_bins; i++) {
                float cur = arr[i];
                arr[i] = 0.25f * prev + 0.50f * cur + 0.25f * arr[i + 1];
                prev = cur;
            }
        };
        smooth3(out_low);
        smooth3(out_mid);
        smooth3(out_high);
    }
    return num_bins;
}

void free_track_analysis_v2(TrackAnalysisV2C analysis) {
    if (analysis.keySignature) {
        free((void*)analysis.keySignature);
    }
    if (analysis.waveformData) {
        free(analysis.waveformData);
    }
}

TrackAnalysisV2C analyze_file_v2(const char* file_path) {
    TrackAnalysisV2C out;
    memset(&out, 0, sizeof(out));
    out.bpm = 120.0;
    out.loudnessDb = -14.0;
    out.energy = 0.5f;
    out.bassRatio = 0.33f;
    out.brightness = 0.5f;
    out.percussiveness = 0.5f;

    AudioAnalysisResult res;
    analyze_audio_v2(file_path, res);

    out.durationSec = res.duration;
    out.bpm = res.bpm;
    out.keySignature = strdup(res.key);
    if (!res.waveform.empty()) {
        out.waveformSize = (int)res.waveform.size();
        out.waveformData = (float*)malloc(res.waveform.size() * sizeof(float));
        memcpy(out.waveformData, res.waveform.data(), res.waveform.size() * sizeof(float));
    }
    out.beatOffsetSec = res.beat_offset_sec;
    out.mixInSec = res.mix_in_sec;
    out.mixOutSec = res.mix_out_sec;
    out.loudnessDb = res.loudness_db;
    out.energy = res.energy;
    out.bassRatio = res.bass_ratio;
    out.brightness = res.brightness;
    out.percussiveness = res.percussiveness;
    return out;
}

void free_track_metadata(TrackMetadataC metadata) {
    if (metadata.keySignature) {
        free((void*)metadata.keySignature);
    }
    if (metadata.waveformData) {
        free(metadata.waveformData);
    }
}

TrackMetadataC analyze_file(const char* file_path) {
    TrackMetadataC meta = {0.0, 120.0, "8A", NULL, 0};
    double dur = 0.0;
    double bpm = 120.0;
    const char* key = "8A";
    std::vector<float> wf;
    analyze_audio(file_path, &dur, &bpm, &key, wf);
    meta.durationSec = dur;
    meta.bpm = bpm;
    meta.keySignature = strdup(key);
    if (!wf.empty()) {
        meta.waveformSize = wf.size();
        meta.waveformData = (float*)malloc(wf.size() * sizeof(float));
        memcpy(meta.waveformData, wf.data(), wf.size() * sizeof(float));
    }
    return meta;
}

const char* get_audio_devices_json() {
    ma_context context;
    if (ma_context_init(NULL, 0, NULL, &context) != MA_SUCCESS) {
        return strdup("[]");
    }
    ma_device_info* pPlaybackDeviceInfos;
    ma_uint32 playbackDeviceCount;
    if (ma_context_get_devices(&context, &pPlaybackDeviceInfos, &playbackDeviceCount, NULL, NULL) != MA_SUCCESS) {
        ma_context_uninit(&context);
        return strdup("[]");
    }
    std::string json = "[";
    json += "{\"name\":\"Default Device\",\"id\":\"default\",\"isDefault\":true}";
    for (ma_uint32 i = 0; i < playbackDeviceCount; i++) {
        json += ",{";
        json += "\"name\":" + json_escape(pPlaybackDeviceInfos[i].name) + ",";
        json += "\"id\":\"" + device_id_to_hex(pPlaybackDeviceInfos[i].id) + "\",";
        json += "\"isDefault\":" + std::string(pPlaybackDeviceInfos[i].isDefault ? "true" : "false");
        json += "}";
    }
    json += "]";
    ma_context_uninit(&context);
    return strdup(json.c_str());
}

int set_audio_device(const char* device_id_hex) {
    ENGINE_LOGI("set_audio_device: %s", device_id_hex);
    g_device_id_hex = device_id_hex;
    if (g_device_initialized) {
        int sr = g_sample_rate;
        int ch = g_channels;
        cleanup_audio_engine();
        return init_audio_engine(sr, ch);
    }
    return 1;
}
