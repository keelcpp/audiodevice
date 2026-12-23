#pragma once

#include "keel/audiodevice.h"
#include "keel/bits.h"
#include "keel/math.h"
#include "keel/static_array.h"
#include "keel/sync.h"
#include "keel/time.h"

namespace keel::audiodevice::detail {

struct DenormalState {
    u64 saved = 0;
    bool active = false;
};

DenormalState enter_denormal_flush() noexcept;
void leave_denormal_flush(DenormalState state) noexcept;

void convert_from_f32_planar_raw(const f32* const* src_planes,
                                 u32 channels,
                                 u32 frames,
                                 void* dst,
                                 SampleFormat dst_format,
                                 ChannelLayout dst_layout) noexcept;

void convert_to_f32_planar_raw(const void* src,
                               SampleFormat src_format,
                               ChannelLayout src_layout,
                               u32 channels,
                               u32 frames,
                               f32* const* dst_planes) noexcept;

// Aligns a frame count up to a multiple of `kSimdAlign / elem_size` so every planar channel pointer is SIMD-aligned.
[[nodiscard]] inline u32 align_frame_stride(u32 frames, usize elem_size) noexcept {
    const usize align_elems = (elem_size >= kSimdAlign) ? 1u : (kSimdAlign / elem_size);
    const usize rem = as<usize>(frames) % align_elems;
    const usize aligned = (rem == 0) ? as<usize>(frames) : (as<usize>(frames) + (align_elems - rem));
    return as<u32>(aligned);
}

// Pre-allocated SIMD-aligned planar buffer [channels][stride_frames] for f32 or f64.
template <typename SampleT>
struct PlanarBuffer {
    Allocator* alloc = nullptr;
    SampleT* raw = nullptr;
    usize raw_bytes = 0;
    u32 channels = 0;
    u32 capacity_frames = 0;
    u32 stride_frames = 0;
    SampleT* planes[kMaxChannels]{};

    PlanarBuffer() noexcept = default;
    ~PlanarBuffer() noexcept { reset(); }

    PlanarBuffer(const PlanarBuffer&) = delete;
    PlanarBuffer& operator=(const PlanarBuffer&) = delete;

    bool init(u32 ch, u32 frames, Allocator* a) noexcept {
        reset();
        if (ch == 0 || frames == 0) return true;
        if (ch > kMaxChannels) return false;
        alloc = a ? a : default_allocator();
        stride_frames = align_frame_stride(frames, sizeof(SampleT));
        raw_bytes = as<usize>(ch) * as<usize>(stride_frames) * sizeof(SampleT);
        raw = static_cast<SampleT*>(alloc->try_alloc_bytes(raw_bytes, kSimdAlign));
        if (!raw) {
            raw_bytes = 0;
            return false;
        }
        mem_zero(raw, raw_bytes);
        channels = ch;
        capacity_frames = frames;
        for (u32 c = 0; c < ch; ++c) {
            planes[c] = raw + as<usize>(c) * as<usize>(stride_frames);
        }
        return true;
    }

    void clear() noexcept {
        if (raw && raw_bytes > 0) {
            mem_zero(raw, raw_bytes);
        }
    }

    void reset() noexcept {
        if (raw && alloc) {
            alloc->free_bytes(raw, raw_bytes, kSimdAlign);
        }
        raw = nullptr;
        raw_bytes = 0;
        channels = 0;
        capacity_frames = 0;
        stride_frames = 0;
        for (u32 c = 0; c < kMaxChannels; ++c) planes[c] = nullptr;
    }
};

using PlanarF32Buffer = PlanarBuffer<f32>;
using PlanarF64Buffer = PlanarBuffer<f64>;

// Pre-allocated SIMD-aligned raw buffer for user-format planar or interleaved data.
struct UserSampleBuffer {
    Allocator* alloc = nullptr;
    u8* raw = nullptr;
    usize raw_bytes = 0;
    u32 channels = 0;
    u32 capacity_frames = 0;
    usize plane_stride_bytes = 0;
    SampleFormat format = SampleFormat::F32;
    ChannelLayout layout = ChannelLayout::Planar;
    void* planes[kMaxChannels]{};
    const void* const_planes[kMaxChannels]{};

    UserSampleBuffer() noexcept = default;
    ~UserSampleBuffer() noexcept { reset(); }

    UserSampleBuffer(const UserSampleBuffer&) = delete;
    UserSampleBuffer& operator=(const UserSampleBuffer&) = delete;

    bool init(u32 ch, u32 frames, SampleFormat fmt, ChannelLayout lay, Allocator* a) noexcept {
        reset();
        if (ch == 0 || frames == 0) return true;
        if (ch > kMaxChannels) return false;
        alloc = a ? a : default_allocator();
        format = fmt;
        layout = lay;
        const usize elem_bytes = sample_format_bytes(fmt);
        if (lay == ChannelLayout::Planar) {
            const usize raw_plane = as<usize>(frames) * elem_bytes;
            const usize rem = raw_plane % kSimdAlign;
            plane_stride_bytes = (rem == 0) ? raw_plane : (raw_plane + (kSimdAlign - rem));
            raw_bytes = as<usize>(ch) * plane_stride_bytes;
        } else {
            plane_stride_bytes = 0;
            raw_bytes = as<usize>(ch) * as<usize>(frames) * elem_bytes;
        }
        raw = static_cast<u8*>(alloc->try_alloc_bytes(raw_bytes, kSimdAlign));
        if (!raw) {
            raw_bytes = 0;
            return false;
        }
        mem_zero(raw, raw_bytes);
        channels = ch;
        capacity_frames = frames;
        if (lay == ChannelLayout::Planar) {
            for (u32 c = 0; c < ch; ++c) {
                planes[c] = raw + as<usize>(c) * plane_stride_bytes;
                const_planes[c] = planes[c];
            }
        }
        return true;
    }

    void reset() noexcept {
        if (raw && alloc) {
            alloc->free_bytes(raw, raw_bytes, kSimdAlign);
        }
        raw = nullptr;
        raw_bytes = 0;
        channels = 0;
        capacity_frames = 0;
        plane_stride_bytes = 0;
        for (u32 c = 0; c < kMaxChannels; ++c) {
            planes[c] = nullptr;
            const_planes[c] = nullptr;
        }
    }
};

// Single-thread planar FIFO used inside the RT audio callback for fixed block-size adaptation.
template <typename SampleT>
struct PlanarFifoT {
    PlanarBuffer<SampleT> buf;
    u32 read_idx = 0;
    u32 write_idx = 0;
    u32 count = 0;

    bool init(u32 channels, u32 capacity_frames, Allocator* alloc) noexcept {
        read_idx = 0;
        write_idx = 0;
        count = 0;
        return buf.init(channels, capacity_frames, alloc);
    }

    void clear() noexcept {
        read_idx = 0;
        write_idx = 0;
        count = 0;
    }

    [[nodiscard]] u32 capacity() const noexcept { return buf.capacity_frames; }
    [[nodiscard]] u32 size() const noexcept { return count; }
    [[nodiscard]] u32 space() const noexcept { return buf.capacity_frames - count; }

    u32 push(const SampleT* const* src, u32 frames) noexcept {
        if (frames == 0 || buf.channels == 0 || buf.capacity_frames == 0) return 0;
        const u32 to_push = min(frames, space());
        if (to_push == 0) return 0;
        const u32 cap = buf.capacity_frames;
        const u32 first = min(to_push, cap - write_idx);
        const u32 second = to_push - first;
        for (u32 c = 0; c < buf.channels; ++c) {
            SampleT* dst = buf.planes[c];
            if (src && src[c]) {
                mem_copy(dst + write_idx, src[c], as<usize>(first) * sizeof(SampleT));
                if (second > 0) {
                    mem_copy(dst, src[c] + first, as<usize>(second) * sizeof(SampleT));
                }
            } else {
                mem_zero(dst + write_idx, as<usize>(first) * sizeof(SampleT));
                if (second > 0) {
                    mem_zero(dst, as<usize>(second) * sizeof(SampleT));
                }
            }
        }
        write_idx = (write_idx + to_push) % cap;
        count += to_push;
        return to_push;
    }

    u32 pop(SampleT* const* dst, u32 frames) noexcept {
        if (frames == 0 || buf.channels == 0 || buf.capacity_frames == 0) return 0;
        const u32 to_pop = min(frames, count);
        if (to_pop == 0) return 0;
        const u32 cap = buf.capacity_frames;
        const u32 first = min(to_pop, cap - read_idx);
        const u32 second = to_pop - first;
        for (u32 c = 0; c < buf.channels; ++c) {
            const SampleT* src = buf.planes[c];
            if (dst && dst[c]) {
                mem_copy(dst[c], src + read_idx, as<usize>(first) * sizeof(SampleT));
                if (second > 0) {
                    mem_copy(dst[c] + first, src, as<usize>(second) * sizeof(SampleT));
                }
            }
        }
        read_idx = (read_idx + to_pop) % cap;
        count -= to_pop;
        return to_pop;
    }
};

using PlanarFifo = PlanarFifoT<f32>;
using PlanarF64Fifo = PlanarFifoT<f64>;

struct StreamRuntime {
    Allocator* alloc = nullptr;
    Backend backend = Backend::Dummy;

    u32 sample_rate = 48000;
    u32 buffer_frames = 256;
    u32 max_hw_frames = 256;
    u32 input_channels = 0;
    u32 output_channels = 0;
    u32 input_first_channel = 0;
    u32 output_first_channel = 0;

    SampleFormat format = SampleFormat::F32;
    ChannelLayout layout = ChannelLayout::Planar;
    ShareMode share_mode = ShareMode::Shared;
    bool fixed_block_size = true;
    bool minimize_latency = true;
    bool flush_denormals = true;
    bool detect_rt_allocations = true;
    bool input_loopback = false;
    bool dummy_realtime_thread = false;
    bool high_precision_path = false; // True when format is F64 or I32 (uses f64 internal pipeline)

    ProcessCallback callback;
    Mutex error_cb_mutex;
    StreamErrorCallback error_callback;

    Atomic<StreamState> state{StreamState::Stopped};
    Atomic<u64> frames_processed{0};
    Atomic<u64> callback_count{0};
    Atomic<u64> input_overflows{0};
    Atomic<u64> output_underflows{0};
    Atomic<u64> clock_drifts{0};
    Atomic<u64> rt_alloc_violations{0};
    Atomic<u64> cpu_load_bits{0};
    Atomic<u64> peak_cpu_load_bits{0};
    Atomic<u32> input_latency_frames{0};
    Atomic<u32> output_latency_frames{0};

    // Pre-allocated RT buffers (allocated once before start()).
    UserSampleBuffer user_in;
    UserSampleBuffer user_out;

    PlanarF32Buffer stage_in;
    PlanarF32Buffer stage_out;
    PlanarFifo in_fifo;
    PlanarFifo out_fifo;

    PlanarF64Buffer stage_in_f64;
    PlanarF64Buffer stage_out_f64;
    PlanarF64Fifo in_fifo_f64;
    PlanarF64Fifo out_fifo_f64;

    bool duplex_primed = false;

    // Optional RT scratch arena (pre-reserved once, reset before each callback).
    Arena* scratch_arena = nullptr;
    usize scratch_arena_bytes = 0;

    ~StreamRuntime() noexcept;

    [[nodiscard]] bool wants_f64_pipeline() const noexcept {
        return format == SampleFormat::F64 || format == SampleFormat::I32;
    }

    [[nodiscard]] bool prepare_buffers(u32 max_backend_frames) noexcept;
    void reset_rt_state() noexcept;

    // Invoked on the audio thread by backends delivering planar f32 hardware blocks.
    CallbackResult process_hardware_f32_planar(const f32* const* hw_in,
                                               f32* const* hw_out,
                                               u32 hw_frames,
                                               StreamStatus status,
                                               u64 timestamp_ns) noexcept;

    // Invoked on the audio thread by backends delivering full-precision planar f64 hardware blocks (I32 / F64).
    CallbackResult process_hardware_f64_planar(const f64* const* hw_in,
                                               f64* const* hw_out,
                                               u32 hw_frames,
                                               StreamStatus status,
                                               u64 timestamp_ns) noexcept;

    void notify_error(Error err, StreamStatus status) noexcept;
    void record_xruns(StreamStatus status) noexcept;

private:
    template <typename SampleT>
    CallbackResult invoke_user_block_t(const SampleT* const* in_samples,
                                       SampleT* const* out_samples,
                                       u32 frames,
                                       StreamStatus status,
                                       u64 timestamp_ns) noexcept;

    template <typename SampleT>
    CallbackResult process_hardware_planar_t(const SampleT* const* hw_in,
                                             SampleT* const* hw_out,
                                             u32 hw_frames,
                                             StreamStatus status,
                                             u64 timestamp_ns,
                                             PlanarBuffer<SampleT>& st_in,
                                             PlanarBuffer<SampleT>& st_out,
                                             PlanarFifoT<SampleT>& i_fifo,
                                             PlanarFifoT<SampleT>& o_fifo) noexcept;
};

struct BackendOps {
    Backend id = Backend::Dummy;

    Result<void*> (*create_context)(Allocator* alloc) = nullptr;
    void (*destroy_context)(void* ctx, Allocator* alloc) = nullptr;
    Result<Array<DeviceInfo>> (*enumerate_devices)(void* ctx, Allocator* alloc) = nullptr;
    Error (*set_device_change_callback)(void* ctx, DeviceChangeCallback cb) = nullptr;
    Error (*show_control_panel)(void* ctx, StringRef device_id) = nullptr;

    Result<void*> (*open_stream)(void* ctx, StreamRuntime* rt, const StreamConfig& cfg) = nullptr;
    Error (*start_stream)(void* stream) = nullptr;
    Error (*stop_stream)(void* stream) = nullptr;
    Error (*abort_stream)(void* stream) = nullptr;
    void (*close_stream)(void* stream, Allocator* alloc) = nullptr;
    Error (*dummy_process_block)(void* stream,
                                 const f32* const* injected_in,
                                 f32* const* captured_out,
                                 u32 frames,
                                 StreamStatus injected_status) = nullptr;
};

[[nodiscard]] const BackendOps* get_dummy_backend() noexcept;
#if defined(KEEL_AUDIODEVICE_HAS_WASAPI)
[[nodiscard]] const BackendOps* get_wasapi_backend() noexcept;
#endif
#if defined(KEEL_AUDIODEVICE_HAS_ASIO)
[[nodiscard]] const BackendOps* get_asio_backend() noexcept;
#endif
#if defined(KEEL_AUDIODEVICE_HAS_ALSA)
[[nodiscard]] const BackendOps* get_alsa_backend() noexcept;
#endif
#if defined(KEEL_AUDIODEVICE_HAS_JACK)
[[nodiscard]] const BackendOps* get_jack_backend() noexcept;
#endif
#if defined(KEEL_AUDIODEVICE_HAS_WEBAUDIO)
[[nodiscard]] const BackendOps* get_webaudio_backend() noexcept;
#endif
#if defined(KEEL_AUDIODEVICE_HAS_USBAUDIO)
[[nodiscard]] const BackendOps* get_usbaudio_backend() noexcept;
#endif

} // namespace keel::audiodevice::detail
