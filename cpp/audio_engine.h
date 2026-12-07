#ifndef AUDIO_ENGINE_H
#define AUDIO_ENGINE_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double durationSec;
    double bpm;
    const char* keySignature;
    float* waveformData;
    int waveformSize;
} TrackMetadataC;

typedef struct {
    double durationSec;
    double bpm;
    const char* keySignature;
    float* waveformData;
    int waveformSize;
    double beatOffsetSec;
    double mixInSec;
    double mixOutSec;
    double loudnessDb;
    float energy;
    float bassRatio;
    float brightness;
    float percussiveness;
} TrackAnalysisV2C;

typedef struct {
    double positionSec;
    double durationSec;
    double bpm;
    double effectiveBpm;
    double beatOffsetSec;
    double tempoRatio;
    float eqBass;
    float eqMid;
    float eqTreble;
    float mixVolume;
    int isPlaying;
    int mixerState;
    double transitionProgress;
    int transitionBars;
    int transitionMode;
    double dropInSec;
    double outroPhraseSec;
    int isPreloaded;
} DeckLiveStateC;

int init_audio_engine(int sample_rate, int channels);
void cleanup_audio_engine();
int load_track(int slot, const char* file_path);
TrackMetadataC get_track_metadata(int slot);
void play_track(int slot);
void pause_track(int slot);
void seek_track(int slot, double position_sec);
void set_track_volume(int slot, float volume);
void set_track_eq(int slot, float bass, float mid, float treble);
void set_track_eq10(int slot, const float* bands);
void set_track_dsp(int slot, float limiter_boost, float stereo_width, float reverb_mix, float bass_boost, float treble_exciter);
void set_track_tempo(int slot, double tempo_ratio);
void set_track_pitch(int slot, double pitch_semi);
double get_track_position(int slot);
int is_track_playing(int slot);
int get_mixer_state();
void set_automix_enabled(int enabled);
void set_crossfade_duration(double duration_sec);
void free_track_metadata(TrackMetadataC metadata);
void set_track_metadata(int slot, double duration, double bpm, const char* key, const float* waveform, int waveform_size);
TrackMetadataC analyze_file(const char* file_path);
TrackAnalysisV2C analyze_file_v2(const char* file_path);
void free_track_analysis_v2(TrackAnalysisV2C analysis);
void set_automix_profile(int mode, double duration_sec, int beat_sync, int bass_swap);
void set_automix_bars(int bars);
void set_track_mix_info(int slot, double bpm, double beat_offset_sec, double loudness_db);
int preload_track(int slot, const char* file_path, double bpm, double beat_offset_sec, double loudness_db);
void start_smart_transition(int from_slot, int to_slot, double target_in_sec);
DeckLiveStateC get_deck_live_state(int slot);
int get_deck_waveform_window(
    int slot,
    double center_sec,
    double window_sec,
    float* out_low,
    float* out_mid,
    float* out_high,
    int num_bins
);
int get_track_spectrum(int slot, float* out_buffer, int max_size);
const char* get_audio_devices_json();
int set_audio_device(const char* device_id_hex);

#ifdef __cplusplus
}
#endif

#endif
