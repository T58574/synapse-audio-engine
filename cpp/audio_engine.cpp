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
#include "dsp.hpp"
#include "analysis.hpp"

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
