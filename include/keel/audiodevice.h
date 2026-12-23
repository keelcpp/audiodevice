#pragma once

#include "keel/arena.h"
#include "keel/array.h"
#include "keel/atomic.h"
#include "keel/error.h"
#include "keel/function.h"
#include "keel/memory.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/small_array.h"
#include "keel/string.h"

namespace keel::audiodevice {

namespace detail {
struct StreamRuntime;
} // namespace detail

inline constexpr u32 kMaxChannels = 64;

enum class Backend : u8 {
    Auto = 0,
    Wasapi,
    Asio,
    Alsa,
    Jack,
    WebAudio,
    UsbAudio,
    Dummy,
};

enum class SampleFormat : u8 {
    U8 = 0, // Unsigned 8-bit PCM (0..255, center 128)
    I8,     // Signed 8-bit PCM (-128..127)
    I16,    // Signed 16-bit PCM
    I24,    // Packed 3-byte signed 24-bit little-endian PCM
    I32,    // Signed 32-bit PCM
    F32,    // IEEE 754 32-bit float
    F64,    // IEEE 754 64-bit float
};

enum class ChannelLayout : u8 {
    Interleaved = 0, // Interleaved frame buffer: data[frame * channels + ch]
    Planar = 1,      // Separate SIMD-aligned buffer per channel: planes[ch][frame]
};

enum class ShareMode : u8 {
    Shared = 0,
    Exclusive,
};

enum class StreamState : u8 {
    Closed = 0,
    Stopped,
    Running,
    Stopping,
};

enum class CallbackResult : u8 {
    Continue = 0,
    Stop,
    Abort,
};

enum class StreamStatus : u32 {
    None              = 0,
    InputOverflow     = 1u << 0,
    OutputUnderflow   = 1u << 1,
    ClockDrift        = 1u << 2,
    DeviceLost        = 1u << 3,
    SampleRateChanged = 1u << 4,
    ResetRequested    = 1u << 5,
    Priming           = 1u << 6,
};

[[nodiscard]] constexpr StreamStatus operator|(StreamStatus a, StreamStatus b) noexcept {
    return from_underlying<StreamStatus>(to_underlying(a) | to_underlying(b));
}

[[nodiscard]] constexpr StreamStatus operator&(StreamStatus a, StreamStatus b) noexcept {
    return from_underlying<StreamStatus>(to_underlying(a) & to_underlying(b));
}

constexpr StreamStatus& operator|=(StreamStatus& a, StreamStatus b) noexcept {
    a = a | b;
    return a;
}

[[nodiscard]] constexpr bool has_status(StreamStatus status, StreamStatus bit) noexcept {
    return (to_underlying(status) & to_underlying(bit)) != 0;
}

enum class DeviceEvent : u8 {
    Added = 0,
    Removed,
    DefaultInputChanged,
    DefaultOutputChanged,
    PropertyChanged,
};

[[nodiscard]] constexpr u32 sample_format_bit(SampleFormat fmt) noexcept {
    return 1u << to_underlying(fmt);
}

[[nodiscard]] constexpr usize sample_format_bytes(SampleFormat fmt) noexcept {
    switch (fmt) {
    case SampleFormat::U8:
    case SampleFormat::I8:
        return 1;
    case SampleFormat::I16:
        return 2;
    case SampleFormat::I24:
        return 3;
    case SampleFormat::I32:
    case SampleFormat::F32:
        return 4;
    case SampleFormat::F64:
        return 8;
    }
    return 0;
}

[[nodiscard]] constexpr StringRef sample_format_name(SampleFormat fmt) noexcept {
    switch (fmt) {
    case SampleFormat::U8:
        return "u8";
    case SampleFormat::I8:
        return "i8";
    case SampleFormat::I16:
        return "i16";
    case SampleFormat::I24:
        return "i24";
    case SampleFormat::I32:
        return "i32";
    case SampleFormat::F32:
        return "f32";
    case SampleFormat::F64:
        return "f64";
    }
    return "unknown";
}

[[nodiscard]] constexpr StringRef backend_name(Backend backend) noexcept {
    switch (backend) {
    case Backend::Auto:
        return "auto";
    case Backend::Wasapi:
        return "wasapi";
    case Backend::Asio:
        return "asio";
    case Backend::Alsa:
        return "alsa";
    case Backend::Jack:
        return "jack";
    case Backend::WebAudio:
        return "webaudio";
    case Backend::UsbAudio:
        return "usbaudio";
    case Backend::Dummy:
        return "dummy";
    }
    return "unknown";
}

struct ChannelInfo {
    u32 index = 0;
    u32 group = 0;
    bool is_input = false;
    String name;

    ChannelInfo() noexcept = default;
    explicit ChannelInfo(Allocator* alloc) noexcept : name(alloc) {}

    [[nodiscard]] ChannelInfo clone(Allocator* alloc = nullptr) const;
};

struct DeviceInfo {
    String id;
    String name;
    Backend backend = Backend::Auto;

    u32 input_channels = 0;
    u32 output_channels = 0;
    u32 duplex_channels = 0;

    bool is_default_input = false;
    bool is_default_output = false;
    bool supports_exclusive = false;
    bool supports_loopback = false;

    u32 preferred_sample_rate = 48000;
    u32 min_buffer_frames = 0;
    u32 max_buffer_frames = 0;
    u32 preferred_buffer_frames = 0;

    u32 native_formats_mask = 0; // Bitmask of sample_format_bit(SampleFormat)
    SmallArray<u32, 16> sample_rates;

    Array<ChannelInfo> input_channel_info;
    Array<ChannelInfo> output_channel_info;

    DeviceInfo() noexcept = default;
    explicit DeviceInfo(Allocator* alloc) noexcept
        : id(alloc), name(alloc), sample_rates(alloc), input_channel_info(alloc), output_channel_info(alloc) {}

    [[nodiscard]] bool supports_format(SampleFormat fmt) const noexcept {
        return (native_formats_mask & sample_format_bit(fmt)) != 0;
    }

    [[nodiscard]] DeviceInfo clone(Allocator* alloc = nullptr) const;
};

struct ChannelSelection {
    StringRef device_id{}; // Empty string selects the backend's default device for this direction
    u32 channels = 0;      // 0 disables this direction
    u32 first_channel = 0; // 0-based channel offset on multichannel hardware
    bool loopback = false; // Capture render output stream (WASAPI loopback / Dummy loopback)
};

struct StreamConfig {
    ChannelSelection output{};
    ChannelSelection input{};

    u32 sample_rate = 48000;
    u32 buffer_frames = 256;

    SampleFormat format = SampleFormat::F32;
    ChannelLayout layout = ChannelLayout::Planar;
    ShareMode share_mode = ShareMode::Shared;

    // When true, guarantees `ProcessContext::frame_count == buffer_frames` even if the OS backend
    // delivers variable-sized quanta (zero overhead when hardware already matches `buffer_frames`).
    bool fixed_block_size = true;

    // Requests minimum latency mode (WASAPI IAudioClient3 / MMCSS Pro Audio, ASIO outputReady).
    bool minimize_latency = true;

    // Sets CPU FTZ/DAZ denormal flushing on the audio thread during callback execution.
    bool flush_denormals = true;

    // Wraps real-time audio callback execution in `keel::NoAllocScope` to catch accidental heap allocations.
    bool detect_rt_allocations = true;

    // Dummy backend: when true, a background timer thread drives blocks automatically on start();
    // when false, blocks are driven deterministically via AudioStream::dummy_process_block().
    bool dummy_realtime_thread = false;

    // Optional pre-allocated per-stream scratch Arena reset before each RT callback (0 = disabled).
    usize scratch_arena_bytes = 0;

    StringRef stream_name = "keel_audiodevice";
};

namespace detail {

template <typename T>
[[nodiscard]] constexpr bool matches_sample_format(SampleFormat fmt) noexcept {
    if constexpr (IsSame<T, u8>) return fmt == SampleFormat::U8;
    else if constexpr (IsSame<T, i8>) return fmt == SampleFormat::I8;
    else if constexpr (IsSame<T, i16>) return fmt == SampleFormat::I16;
    else if constexpr (IsSame<T, i32>) return fmt == SampleFormat::I32;
    else if constexpr (IsSame<T, f32>) return fmt == SampleFormat::F32;
    else if constexpr (IsSame<T, f64>) return fmt == SampleFormat::F64;
    else return false;
}

} // namespace detail

struct ProcessContext {
    u32 frame_count = 0;
    u32 input_channels = 0;
    u32 output_channels = 0;
    u32 sample_rate = 0;

    SampleFormat format = SampleFormat::F32;
    ChannelLayout layout = ChannelLayout::Planar;
    StreamStatus status = StreamStatus::None;

    u64 frame_position = 0;
    f64 stream_time_sec = 0.0;
    u64 timestamp_ns = 0;

    Arena* scratch = nullptr;

    template <typename T>
    [[nodiscard]] ArrayRef<T> in_channel(u32 ch) const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Planar);
        KEEL_ASSERT(detail::matches_sample_format<T>(format));
        KEEL_ASSERT(m_input_planes != nullptr && ch < input_channels);
        return ArrayRef<T>(static_cast<const T*>(m_input_planes[ch]), as<usize>(frame_count));
    }

    template <typename T>
    [[nodiscard]] MutArrayRef<T> out_channel(u32 ch) noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Planar);
        KEEL_ASSERT(detail::matches_sample_format<T>(format));
        KEEL_ASSERT(m_output_planes != nullptr && ch < output_channels);
        return MutArrayRef<T>(static_cast<T*>(m_output_planes[ch]), as<usize>(frame_count));
    }

    [[nodiscard]] ByteRef in_channel_bytes(u32 ch) const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Planar);
        KEEL_ASSERT(m_input_planes != nullptr && ch < input_channels);
        return ByteRef(static_cast<const u8*>(m_input_planes[ch]),
                       as<usize>(frame_count) * sample_format_bytes(format));
    }

    [[nodiscard]] MutByteRef out_channel_bytes(u32 ch) noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Planar);
        KEEL_ASSERT(m_output_planes != nullptr && ch < output_channels);
        return MutByteRef(static_cast<u8*>(m_output_planes[ch]),
                          as<usize>(frame_count) * sample_format_bytes(format));
    }

    template <typename T>
    [[nodiscard]] ArrayRef<T> in_interleaved() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Interleaved);
        KEEL_ASSERT(detail::matches_sample_format<T>(format));
        if (!m_input_interleaved || input_channels == 0 || frame_count == 0) return {};
        return ArrayRef<T>(static_cast<const T*>(m_input_interleaved),
                           as<usize>(frame_count) * as<usize>(input_channels));
    }

    template <typename T>
    [[nodiscard]] MutArrayRef<T> out_interleaved() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Interleaved);
        KEEL_ASSERT(detail::matches_sample_format<T>(format));
        if (!m_output_interleaved || output_channels == 0 || frame_count == 0) return {};
        return MutArrayRef<T>(static_cast<T*>(m_output_interleaved),
                              as<usize>(frame_count) * as<usize>(output_channels));
    }

    [[nodiscard]] ByteRef in_interleaved_bytes() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Interleaved);
        if (!m_input_interleaved || input_channels == 0 || frame_count == 0) return {};
        return ByteRef(static_cast<const u8*>(m_input_interleaved),
                       as<usize>(frame_count) * as<usize>(input_channels) * sample_format_bytes(format));
    }

    [[nodiscard]] MutByteRef out_interleaved_bytes() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(layout == ChannelLayout::Interleaved);
        if (!m_output_interleaved || output_channels == 0 || frame_count == 0) return {};
        return MutByteRef(static_cast<u8*>(m_output_interleaved),
                          as<usize>(frame_count) * as<usize>(output_channels) * sample_format_bytes(format));
    }

private:
    friend struct detail::StreamRuntime;
    const void* const* m_input_planes = nullptr;
    void* const* m_output_planes = nullptr;
    const void* m_input_interleaved = nullptr;
    void* m_output_interleaved = nullptr;
};

struct StreamMetrics {
    u64 frames_processed = 0;
    u64 callback_count = 0;
    u64 input_overflows = 0;
    u64 output_underflows = 0;
    u64 clock_drifts = 0;
    u64 rt_alloc_violations = 0;
    f64 cpu_load = 0.0;
    f64 peak_cpu_load = 0.0;
    f64 stream_time_sec = 0.0;
    u32 input_latency_frames = 0;
    u32 output_latency_frames = 0;
};

using ProcessCallback = Function<CallbackResult(ProcessContext&)>;
using DeviceChangeCallback = Function<void(DeviceEvent, StringRef)>;
using StreamErrorCallback = Function<void(Error, StreamStatus)>;

// Lock-free single-producer / single-consumer multichannel `f32` audio ring buffer for RT <-> non-RT transfer.
class AudioRingBuffer {
public:
    AudioRingBuffer() noexcept = default;
    ~AudioRingBuffer() noexcept;

    AudioRingBuffer(const AudioRingBuffer&) = delete;
    AudioRingBuffer& operator=(const AudioRingBuffer&) = delete;
    AudioRingBuffer(AudioRingBuffer&& other) noexcept;
    AudioRingBuffer& operator=(AudioRingBuffer&& other) noexcept;

    [[nodiscard]] static Result<AudioRingBuffer> create(u32 channels,
                                                        u32 min_capacity_frames,
                                                        Allocator* alloc = nullptr);

    // Returns number of frames actually written (<= frames). Safe to call from single producer thread.
    // Empty channel slices (or empty `channels` / `samples`) write silence for up to `frames` frames.
    [[nodiscard]] u32 write_planar(ArrayRef<ArrayRef<f32>> channels, u32 frames) noexcept;
    [[nodiscard]] u32 write_interleaved(ArrayRef<f32> samples, u32 frames) noexcept;

    // Returns number of frames actually read (<= frames). Safe to call from single consumer thread.
    [[nodiscard]] u32 read_planar(u32 frames, ArrayRef<MutArrayRef<f32>> out_channels) noexcept;
    [[nodiscard]] u32 read_interleaved(u32 frames, MutArrayRef<f32> out_samples) noexcept;

    // Drops up to `frames` readable frames from the consumer side. Returns number dropped.
    [[nodiscard]] u32 discard(u32 frames) noexcept;

    void clear() noexcept;

    [[nodiscard]] u32 channels() const noexcept { return m_channels; }
    [[nodiscard]] u32 capacity_frames() const noexcept { return m_capacity; }
    [[nodiscard]] u32 available_read() const noexcept;
    [[nodiscard]] u32 available_write() const noexcept;
    [[nodiscard]] bool is_valid() const noexcept { return m_data != nullptr && m_capacity > 0; }

private:
    Allocator* m_alloc = nullptr;
    f32* m_data = nullptr; // Planar storage: [ch * m_capacity + idx], SIMD-aligned
    u32 m_channels = 0;
    u32 m_capacity = 0; // Always a power of two
    u32 m_mask = 0;
    Atomic<u64> m_write_pos{0};
    Atomic<u64> m_read_pos{0};
};

class AudioContext;

// Move-only RAII real-time audio stream. Automatically stops and closes on destruction.
class AudioStream {
public:
    AudioStream() noexcept = default;
    ~AudioStream() noexcept;

    AudioStream(const AudioStream&) = delete;
    AudioStream& operator=(const AudioStream&) = delete;
    AudioStream(AudioStream&& other) noexcept;
    AudioStream& operator=(AudioStream&& other) noexcept;

    [[nodiscard]] Error start() noexcept;
    [[nodiscard]] Error stop() noexcept;
    [[nodiscard]] Error abort() noexcept;
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] StreamState state() const noexcept;
    [[nodiscard]] Backend backend() const noexcept;

    [[nodiscard]] u32 sample_rate() const noexcept;
    [[nodiscard]] u32 buffer_frames() const noexcept;
    [[nodiscard]] u32 input_channels() const noexcept;
    [[nodiscard]] u32 output_channels() const noexcept;
    [[nodiscard]] SampleFormat format() const noexcept;
    [[nodiscard]] ChannelLayout layout() const noexcept;

    [[nodiscard]] StreamMetrics metrics() const noexcept;
    void reset_peak_cpu_load() noexcept;

    [[nodiscard]] Error set_error_callback(StreamErrorCallback callback);

    // Deterministic manual stepping for `Backend::Dummy` streams (returns NotSupported on other backends).
    // `injected_in` / `captured_out` are optional planar f32 slices of size [channels][frames].
    // If `frames == 0`, uses the stream's configured `buffer_frames`.
    [[nodiscard]] Error dummy_process_block(u32 frames = 0,
                                            StreamStatus injected_status = StreamStatus::None) noexcept {
        return dummy_process_block(frames, injected_status, {}, {});
    }
    [[nodiscard]] Error dummy_process_block(u32 frames,
                                            ArrayRef<ArrayRef<f32>> injected_in,
                                            ArrayRef<MutArrayRef<f32>> captured_out = {}) noexcept {
        return dummy_process_block(frames, StreamStatus::None, injected_in, captured_out);
    }
    [[nodiscard]] Error dummy_process_block(u32 frames,
                                            StreamStatus injected_status,
                                            ArrayRef<ArrayRef<f32>> injected_in,
                                            ArrayRef<MutArrayRef<f32>> captured_out = {}) noexcept;

private:
    friend class AudioContext;
    struct Impl;
    explicit AudioStream(Impl* impl) noexcept : m_impl(impl) {}
    Impl* m_impl = nullptr;
};

// Move-only RAII audio backend context for device discovery, hot-plug notifications, and opening streams.
class AudioContext {
public:
    AudioContext() noexcept = default;
    ~AudioContext() noexcept;

    AudioContext(const AudioContext&) = delete;
    AudioContext& operator=(const AudioContext&) = delete;
    AudioContext(AudioContext&& other) noexcept;
    AudioContext& operator=(AudioContext&& other) noexcept;

    [[nodiscard]] static Array<Backend> available_backends(Allocator* alloc = nullptr);

    [[nodiscard]] static Result<AudioContext> create(Backend backend = Backend::Auto,
                                                     Allocator* alloc = nullptr);

    [[nodiscard]] bool is_valid() const noexcept { return m_impl != nullptr; }
    [[nodiscard]] Backend backend() const noexcept;

    [[nodiscard]] Result<Array<DeviceInfo>> enumerate_devices(Allocator* alloc = nullptr) const;
    [[nodiscard]] Result<DeviceInfo> default_output_device(Allocator* alloc = nullptr) const;
    [[nodiscard]] Result<DeviceInfo> default_input_device(Allocator* alloc = nullptr) const;
    [[nodiscard]] Result<DeviceInfo> find_device(StringRef device_id, Allocator* alloc = nullptr) const;

    [[nodiscard]] Error set_device_change_callback(DeviceChangeCallback callback);

    [[nodiscard]] Result<AudioStream> open_stream(const StreamConfig& config,
                                                  ProcessCallback callback,
                                                  Allocator* alloc = nullptr);

    // Opens the hardware driver's native control panel (supported on ASIO; returns NotSupported elsewhere).
    [[nodiscard]] Error show_control_panel(StringRef device_id = {});

private:
    struct Impl;
    explicit AudioContext(Impl* impl) noexcept : m_impl(impl) {}
    Impl* m_impl = nullptr;
};

// Type-safe sample format & channel layout conversion utilities (f64 intermediate for full 32/53-bit fidelity).
[[nodiscard]] Error convert_from_f32_planar_to_interleaved(ArrayRef<ArrayRef<f32>> src_planes,
                                                           SampleFormat dst_format,
                                                           u32 channels,
                                                           u32 frames,
                                                           MutByteRef dst) noexcept;

[[nodiscard]] Error convert_from_f32_planar_to_planar(ArrayRef<ArrayRef<f32>> src_planes,
                                                      SampleFormat dst_format,
                                                      u32 channels,
                                                      u32 frames,
                                                      ArrayRef<MutByteRef> dst_planes) noexcept;

[[nodiscard]] Error convert_interleaved_to_f32_planar(ByteRef src,
                                                      SampleFormat src_format,
                                                      u32 channels,
                                                      u32 frames,
                                                      ArrayRef<MutArrayRef<f32>> dst_planes) noexcept;

[[nodiscard]] Error convert_planar_to_f32_planar(ArrayRef<ByteRef> src_planes,
                                                 SampleFormat src_format,
                                                 u32 channels,
                                                 u32 frames,
                                                 ArrayRef<MutArrayRef<f32>> dst_planes) noexcept;

[[nodiscard]] Error convert_samples_interleaved(ByteRef src,
                                                SampleFormat src_format,
                                                SampleFormat dst_format,
                                                u32 channels,
                                                u32 frames,
                                                MutByteRef dst) noexcept;

[[nodiscard]] Error convert_samples_planar(ArrayRef<ByteRef> src_planes,
                                           SampleFormat src_format,
                                           SampleFormat dst_format,
                                           u32 channels,
                                           u32 frames,
                                           ArrayRef<MutByteRef> dst_planes) noexcept;

[[nodiscard]] Error convert_samples_planar_to_interleaved(ArrayRef<ByteRef> src_planes,
                                                          SampleFormat src_format,
                                                          SampleFormat dst_format,
                                                          u32 channels,
                                                          u32 frames,
                                                          MutByteRef dst) noexcept;

[[nodiscard]] Error convert_samples_interleaved_to_planar(ByteRef src,
                                                          SampleFormat src_format,
                                                          SampleFormat dst_format,
                                                          u32 channels,
                                                          u32 frames,
                                                          ArrayRef<MutByteRef> dst_planes) noexcept;

} // namespace keel::audiodevice
