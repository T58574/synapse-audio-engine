# Synapse Audio Engine

High-performance real-time C++17 audio engine and DJ DSP pipeline with native Rust FFI bindings, powering the Synapse Audio Player & Auto-DJ Workstation.

## Features

- **Dual-Deck Real-Time Mixer:** Simultaneous Slot 0 and Slot 1 decoding, continuous time-stretching via Signalsmith Stretch, and lock-free background preloading (`preload_track`).
- **Beatlock PLL & Smart Transitions:** Sample-accurate phase alignment, Signalsmith Stretch latency compensation, dual-deck Master-Sync BPM glide, and per-block Beatlock PLL during transitions.
- **24 dB/oct Linkwitz-Riley DJ Isolator:** Click-free per-sample smoothed 3-band crossover with bar-snapped full-kill bass swap.
- **Structural Phrase & Breakdown Detection:** Low-band (<150 Hz) onset BPM detection with octave folding (`[85..175]` BPM), 5 ms 3-band RGB waveform extraction, 16-beat square alignment, first-drop detection (`drop_in_sec`), and post-Drop-1 breakdown-to-Drop-2 cueing (`outro_phrase_sec`).
- **Anti-Aliased Scrolling Waveforms:** Box-filtered and spatially smoothed 3-band waveform windows (`get_deck_waveform_window`) for flicker-free 60 FPS GPU rendering.
- **Studio DSP Processing Suite:**
  - 10-Band ISO Graphic Equalizer (31.25 Hz – 16 kHz)
  - Peak Limiter & Maximizer with soft-knee saturation
  - Stereo Widener (Mid/Side processing)
  - Algorithmic Schroeder Reverb
  - Dynamic Harmonic Bass Enhancer
  - High-Frequency Exciter / Air booster
  - Integrated loudness normalization (-14 dB target, ±6 dB clamp)
- **64-Band Live FFT Visualizer:** Logarithmic frequency binning with pink-noise tilt compensation.
- **Multi-Platform Backend:** Windows (WASAPI), Linux (ALSA/PulseAudio/JACK), macOS (CoreAudio) via `miniaudio`.

## Module Structure

```text
cpp/
├── audio_engine.h    # C FFI public contract
├── audio_engine.cpp  # Realtime mixer, Beatlock PLL, deck lifecycle, device management
├── dsp.hpp           # Biquad, LR4 24 dB/oct isolator, 10-band EQ, limiter, reverb, FX
├── analysis.hpp      # Internal analysis declarations
└── analysis.cpp      # Offline BPM/key/energy analysis, 5 ms RGB waves, phrase/drop detector
src/
└── lib.rs            # Rust FFI bindings
```

## Usage in Cargo

```toml
[dependencies]
synapse-audio-engine = { git = "https://github.com/T58574/synapse-audio-engine.git" }
```

## License

MIT
