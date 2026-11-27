# Спецификация: `keelcpp/audiodevice`

`keelcpp/audiodevice` — кроссплатформенная C++20 библиотека для низколатентного многоканального ввода-вывода звука в реальном времени (RT-DSP), построенная на [`keelcpp/keel`](https://github.com/keelcpp/keel) под лицензией **0BSD**.

## Цели и принципы

1. **Профессиональное многоканальное аудио и ЦОС в реальном времени.**
   - Первоклассная поддержка **Planar (поканальных)** буферов `f32`/`f64` с выравниванием `keel::kSimdAlign`, а также `Interleaved` и целочисленных форматов `i8`, `i16`, `i24` (packed 3-byte), `i32`.
   - Двойной внутренний тракт точности: `f32` planar для `I8`/`I16`/`I24`/`F32` (без потерь до 24 бит) и полноразрядный `f64` planar для `I32`/`F64` (без усечения 32-битного/53-битного сигнала).
   - Выбор подмножества каналов на многоканальных интерфейсах (`first_channel` + `channels`, поддержка до 64+ каналов и чтение имён каналов).
   - Опциональный **адаптер фиксированного размера блока (`fixed_block_size`)** для FFT/STFT/блочного ЦОС: гарантирует точный `frame_count == buffer_frames`, обходя буферизацию с нулевой доп. задержкой, когда бэкенд уже отдаёт требуемый блок.
   - Автоматическое включение **FTZ/DAZ** (Flush-To-Zero / Denormals-Are-Zero) на аудиопотоке, чтобы IIR-фильтры и затухания не вызывали xrun.
   - Автономное время жизни `AudioStream`: открытый поток не зависит от `AudioContext` и корректно работает и закрывается даже после его уничтожения.
   - Lock-free телеметрия (`cpu_load`, `peak_cpu_load`, `input_overflows`, `output_underflows`, `clock_drifts`, `frame_position`, задержки в фреймах) и встроенный RT-safe SPSC `AudioRingBuffer`.
   - Опциональный предвыделенный per-stream `keel::Arena` scratch-буфер (сбрасывается перед каждым вызовом колбэка — ноль обращений к системному аллокатору на audio thread).
2. **Идиоматика `keel`:**
   - Move-only RAII (`AudioContext`, `AudioStream`, `AudioRingBuffer`), обработка ошибок через `keel::Result<T>` и `keel::Error`, полная совместимость с `-fno-exceptions -fno-rtti`.
   - Лёгкий публичный заголовок `include/keel/audiodevice.h` без STL и системных заголовков ОС.
   - Жёсткая проверка через `keel_enforce_guidelines` (`BAN_RAW_INTS ALL`, `BAN_RAW_FLOATS ALL`).
3. **Чистая лицензия `0BSD`:**
   - Никакие сторонние проприетарные SDK не включаются в репозиторий.
   - Бэкенд **ASIO** компилируется опционально (`-DKEEL_AUDIODEVICE_ENABLE_ASIO=ON -DKEEL_AUDIODEVICE_ASIO_SDK_DIR=...`) при наличии внешнего Steinberg ASIO SDK у пользователя.
   - Бэкенды **ALSA** и **JACK** на Linux загружаются динамически в рантайме через `keel::DynLib` без `-dev` зависимостей при сборке.

## Платформы и бэкенды

| Платформа | Бэкенд | Особенности |
| :--- | :--- | :--- |
| **Windows** | `Backend::Wasapi` | Event-driven Shared (`IAudioClient3` low-latency) и Exclusive, `WAVE_FORMAT_EXTENSIBLE` >2 кан., Loopback capture системного звука, MMCSS `Pro Audio`, hot-plug уведомления, full-duplex с SPSC-мостом. |
| **Windows (опц.)** | `Backend::Asio` | Нативный многоканальный синхронный full-duplex, planar zero-copy (`Float32`/`Float64`) + все PCM форматы ASIO (`Int16`/`Int24`/`Int32`/`Int32LSB16..24`/MSB), `bufferSwitchTimeInfo`, `getLatencies`, `outputReady`, `controlPanel`, имена каналов. |
| **Linux** | `Backend::Alsa` | Динамическая загрузка `libasound.so.2`, прямой доступ к `hw:`/`plughw:`/`default`, interleaved и non-interleaved, многоканальность, `snd_pcm_link` для синхронного full-duplex. |
| **Linux** | `Backend::Jack` | Динамическая загрузка `libjack.so.0` (работает и с PipeWire через `pipewire-jack`), нативный planar `f32`, многоканальный роутинг физических портов, RT-xrun и CPU-load. |
| **WebAssembly** | `Backend::WebAudio` | Emscripten Wasm `AudioWorklet` (дискретный многоканальный I/O, planar `f32`, 128-фреймовый квант + автоматический block-size adapter). |
| **Все ОС / CI** | `Backend::Dummy` | Детерминированный многоканальный виртуальный бэкенд (ручной `dummy_process_block` и фоновый таймерный режим, loopback, инъекция xrun). |
