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
#include <windows.h>
#endif

#include <vector>
#include <string>
#include <cmath>
#include <algorithm>
#include <complex>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#include "signalsmith-linear/fft.h"
#include "analysis.hpp"
#include "audio_engine.h"

#ifdef _WIN32
static std::wstring utf8_to_wstring_analysis(const std::string& str) {
    if (str.empty()) return L"";
    int size_needed = MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), NULL, 0);
    std::wstring wstrTo(size_needed, 0);
    MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), &wstrTo[0], size_needed);
    return wstrTo;
}
#endif

static const double major_template[12] = {6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88};
static const double minor_template[12] = {6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17};

const char* get_camelot_key(int key_index, bool is_minor) {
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

const char* get_shifted_key(const char* camelot, int semitones) {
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

bool keys_compatible(const char* k1, const char* k2) {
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

void fft(std::vector<std::complex<double>>& a) {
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
ma_result init_decoder_fixed(const char* file_path, ma_decoder* dec) {
    ma_decoder_config cfg = ma_decoder_config_init(
        ma_format_f32, 2, g_sample_rate);
#ifdef _WIN32
    std::wstring wpath = utf8_to_wstring_analysis(file_path);
    return ma_decoder_init_file_w(wpath.c_str(), &cfg, dec);
#else
    return ma_decoder_init_file(file_path, &cfg, dec);
#endif
}

// Надёжно вычисляет длительность в секундах. Сначала пробует быстрый путь
// через ma_decoder_get_length_in_pcm_frames; если он возвращает 0 (типично
// для VBR MP3 без заголовка), делает полный проход подсчёта фреймов.
double compute_decoder_duration(ma_decoder* dec) {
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


void analyze_audio_v2(const char* file_path, AudioAnalysisResult& out) {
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

void analyze_audio(const char* file_path, double* out_duration, double* out_bpm, const char** out_key, std::vector<float>& out_waveform) {
    AudioAnalysisResult res;
    analyze_audio_v2(file_path, res);
    *out_duration = res.duration;
    *out_bpm = res.bpm;
    *out_key = res.key;
    out_waveform = std::move(res.waveform);
}

void build_deck_rgb_waveform(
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
