use libc::{c_char, c_double, c_float, c_int};

#[repr(C)]
pub struct TrackMetadataC {
    pub duration_sec: f64,
    pub bpm: f64,
    pub key_signature: *const c_char,
    pub waveform_data: *mut f32,
    pub waveform_size: c_int,
}

#[repr(C)]
pub struct TrackAnalysisV2C {
    pub duration_sec: f64,
    pub bpm: f64,
    pub key_signature: *const c_char,
    pub waveform_data: *mut f32,
    pub waveform_size: c_int,
    pub beat_offset_sec: f64,
    pub mix_in_sec: f64,
    pub mix_out_sec: f64,
    pub loudness_db: f64,
    pub energy: f32,
    pub bass_ratio: f32,
    pub brightness: f32,
    pub percussiveness: f32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct DeckLiveStateC {
    pub position_sec: f64,
    pub duration_sec: f64,
    pub bpm: f64,
    pub effective_bpm: f64,
    pub beat_offset_sec: f64,
    pub tempo_ratio: f64,
    pub eq_bass: f32,
    pub eq_mid: f32,
    pub eq_treble: f32,
    pub mix_volume: f32,
    pub is_playing: c_int,
    pub mixer_state: c_int,
    pub transition_progress: f64,
    pub transition_bars: c_int,
    pub transition_mode: c_int,
    pub drop_in_sec: f64,
    pub outro_phrase_sec: f64,
    pub is_preloaded: c_int,
}

extern "C" {
    pub fn init_audio_engine(sample_rate: c_int, channels: c_int) -> c_int;
    pub fn cleanup_audio_engine();
    pub fn load_track(slot: c_int, file_path: *const c_char) -> c_int;
    pub fn get_track_metadata(slot: c_int) -> TrackMetadataC;
    pub fn play_track(slot: c_int);
    pub fn pause_track(slot: c_int);
    pub fn seek_track(slot: c_int, position_sec: c_double);
    pub fn set_track_volume(slot: c_int, volume: c_float);
    pub fn set_track_eq(slot: c_int, bass: c_float, mid: c_float, treble: c_float);
    pub fn set_track_eq10(slot: c_int, bands: *const c_float);
    pub fn set_track_dsp(
        slot: c_int,
        limiter_boost: c_float,
        stereo_width: c_float,
        reverb_mix: c_float,
        bass_boost: c_float,
        treble_exciter: c_float,
    );
    pub fn set_track_tempo(slot: c_int, tempo_ratio: c_double);
    pub fn set_track_pitch(slot: c_int, pitch_semi: c_double);
    pub fn get_track_position(slot: c_int) -> c_double;
    pub fn is_track_playing(slot: c_int) -> c_int;
    pub fn get_mixer_state() -> c_int;
    pub fn set_automix_enabled(enabled: c_int);
    pub fn set_crossfade_duration(duration_sec: c_double);
    pub fn free_track_metadata(metadata: TrackMetadataC);
    pub fn set_track_metadata(
        slot: c_int,
        duration: c_double,
        bpm: c_double,
        key: *const c_char,
        waveform: *const c_float,
        waveform_size: c_int,
    );
    pub fn analyze_file(file_path: *const c_char) -> TrackMetadataC;
    pub fn analyze_file_v2(file_path: *const c_char) -> TrackAnalysisV2C;
    pub fn free_track_analysis_v2(analysis: TrackAnalysisV2C);
    pub fn set_automix_profile(
        mode: c_int,
        duration_sec: c_double,
        beat_sync: c_int,
        bass_swap: c_int,
    );
    pub fn set_automix_bars(bars: c_int);
    pub fn set_track_mix_info(
        slot: c_int,
        bpm: c_double,
        beat_offset_sec: c_double,
        loudness_db: c_double,
    );
    pub fn preload_track(
        slot: c_int,
        file_path: *const c_char,
        bpm: c_double,
        beat_offset_sec: c_double,
        loudness_db: c_double,
    ) -> c_int;
    pub fn start_smart_transition(
        from_slot: c_int,
        to_slot: c_int,
        target_in_sec: c_double,
    );
    pub fn get_deck_live_state(slot: c_int) -> DeckLiveStateC;
    pub fn get_deck_waveform_window(
        slot: c_int,
        center_sec: c_double,
        window_sec: c_double,
        out_low: *mut c_float,
        out_mid: *mut c_float,
        out_high: *mut c_float,
        num_bins: c_int,
    ) -> c_int;
    pub fn get_track_spectrum(slot: c_int, out_buffer: *mut c_float, max_size: c_int) -> c_int;
    pub fn get_audio_devices_json() -> *const c_char;
    pub fn set_audio_device(device_id_hex: *const c_char) -> c_int;
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_engine_init_and_idle_calls() {
        unsafe {
            let ok = init_audio_engine(44100, 2);
            assert_eq!(ok, 1);
            assert_eq!(is_track_playing(0), 0);
            assert_eq!(get_mixer_state(), 0);
            set_automix_profile(1, 10.0, 1, 1);
            set_automix_bars(8);
            set_track_mix_info(0, 128.0, 0.12, -11.5);
            let live = get_deck_live_state(0);
            assert_eq!(live.is_playing, 0);
            let mut l = [0.0f32; 8];
            let mut m = [0.0f32; 8];
            let mut h = [0.0f32; 8];
            assert_eq!(
                get_deck_waveform_window(0, 0.0, 8.0, l.as_mut_ptr(), m.as_mut_ptr(), h.as_mut_ptr(), 8),
                0
            );
            cleanup_audio_engine();
        }
    }
}
