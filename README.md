# keelcpp/audiodevice

Low-latency multichannel real-time audio I/O library for real-time DSP, built on [`keelcpp/keel`](https://github.com/keelcpp/keel) under the **0BSD** license.

## SAST Tools

[![PVS-Studio](https://img.shields.io/badge/PVS--Studio-SAST%20Verified-01a8e5?style=for-the-badge)](https://pvs-studio.com/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source)

[PVS-Studio](https://pvs-studio.com/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source) - static code analyzer for Enterprise (C, C++, C#, Go, and Java) and Web (JS and TS) development.

## Features

- **Multichannel RT-DSP First:** Native SIMD-aligned (`keel::kSimdAlign`) **Planar** and **Interleaved** buffers (`i8`, `i16`, `i24`, `i32`, `f32`, `f64`), channel subset selection (`first_channel` + `channels`), channel names, optional fixed DSP block-size adapter, FTZ/DAZ denormal flushing, per-callback pre-allocated `keel::Arena` scratch memory, lock-free `AudioRingBuffer`, and real-time `StreamMetrics` (`cpu_load`, `peak_cpu_load`, `xrun` counters, latencies).
- **Cross-Platform Backends:**
  - **Windows:** Native **WASAPI** (Event-Driven Shared with `IAudioClient3` low-latency, Exclusive `WAVE_FORMAT_EXTENSIBLE` multichannel, Loopback system capture, MMCSS `Pro Audio`, device hot-plug) + optional **ASIO** (`-DKEEL_AUDIODEVICE_ENABLE_ASIO=ON -DKEEL_AUDIODEVICE_ASIO_SDK_DIR=...`, external Steinberg ASIO SDK — never vendored).
  - **Linux:** **ALSA** (`libasound.so.2`) and **JACK / PipeWire-JACK** (`libjack.so.0`) loaded dynamically at runtime via `keel::DynLib` with zero link-time `-dev` dependencies.
  - **WebAssembly (Emscripten):** **WebAudio `AudioWorklet`** (`-sAUDIO_WORKLET=1 -sWASM_WORKERS=1`) with discrete multichannel planar `f32` I/O.
  - **All Platforms / CI:** Deterministic multichannel **Dummy** backend with loopback and manual block stepping (`dummy_process_block`).
- **Zero STL Header Bloat & Exception-Neutral:** Featherweight `include/keel/audiodevice.h`, compiles cleanly with `-fno-exceptions -fno-rtti`, `Result<T>`/`Error` error handling, move-only RAII.

## Building

```bash
# Standard build (WASAPI + Dummy on Windows; ALSA + JACK + Dummy on Linux)
cmake -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# Windows with optional Steinberg ASIO backend
cmake -B build -DKEEL_AUDIODEVICE_ENABLE_ASIO=ON -DKEEL_AUDIODEVICE_ASIO_SDK_DIR="C:/Program Files/ASIOSDK"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

## License

Zero-Clause BSD ([0BSD](LICENSE)).
