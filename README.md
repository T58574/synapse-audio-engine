# Synapse Audio Engine

High-performance real-time C++ audio engine and DSP pipeline with native Rust FFI bindings, designed for the Synapse Cyberpunk DAW & Audio Player.

## Features

- **Dual-Deck Audio Playback:** Slot 0 and Slot 1 simultaneous decoding and mixer control.
- **Constant-Power Equal Crossfade:** Sinusoidal equal-power crossfader with automatic beat-sync automixing.
- **10-Band Biquad Graphic Equalizer:** ISO standard frequencies (31.25 Hz - 16 kHz).
- **3-Band DJ Isolator:** Steep crossover LP/HP filters for DJ-style isolation and mixing.
- **Studio DSP Processing Suite:**
  - Peak Limiter & Maximizer with soft-knee saturation
  - Stereo Widener (Mid/Side processing)
  - Algorithmic Schroeder Reverb
  - Dynamic Harmonic Bass Enhancer
  - High-frequency Exciter / Air booster
- **64-Band Live FFT Visualizer:** Logarithmic frequency binning (35 Hz - 18 kHz) with pink-noise tilt compensation.
- **Track Audio Analysis:** Offline BPM detection, Camelot harmonic key detection, and waveform peak extraction.
- **Multi-Platform Support:** Windows (WASAPI), Linux (ALSA/PulseAudio/JACK), macOS (CoreAudio).

## Usage in Cargo

```toml
[dependencies]
synapse-audio-engine = { git = "https://github.com/T58574/synapse-audio-engine.git" }
```

## License

MIT
