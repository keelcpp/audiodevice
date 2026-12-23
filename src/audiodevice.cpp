#include "audiodevice_internal.h"
#include "keel/arena.h"
#include "keel/memory_diag.h"

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if !defined(KEEL_FREESTANDING)
#include <immintrin.h>
#endif
#define KEEL_AUDIODEVICE_X86 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#define KEEL_AUDIODEVICE_ARM64 1
#endif

namespace keel::audiodevice {

namespace detail {

DenormalState enter_denormal_flush() noexcept {
    DenormalState st{};
#if defined(KEEL_AUDIODEVICE_X86)
#if defined(KEEL_FREESTANDING) && (defined(__clang__) || defined(__GNUC__))
    u32 csr = 0u;
    __asm__ __volatile__("stmxcsr %0" : "=m"(csr));
    st.saved = as<u64>(csr);
    st.active = true;
    const u32 next = csr | 0x8040u;
    __asm__ __volatile__("ldmxcsr %0" : : "m"(next));
#elif !defined(KEEL_FREESTANDING)
    const u32 csr = as<u32>(_mm_getcsr());
    st.saved = as<u64>(csr);
    st.active = true;
    // Set FTZ (bit 15 = 0x8000) and DAZ (bit 6 = 0x0040)
    _mm_setcsr(csr | 0x8040u);
#endif
#elif defined(KEEL_AUDIODEVICE_ARM64) && (defined(__clang__) || defined(__GNUC__))
    u64 fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    st.saved = fpcr;
    st.active = true;
    const u64 next = fpcr | (1ULL << 24);
    __asm__ __volatile__("msr fpcr, %0" : : "r"(next));
#endif
    return st;
}

void leave_denormal_flush(DenormalState state) noexcept {
    if (!state.active) return;
#if defined(KEEL_AUDIODEVICE_X86)
#if defined(KEEL_FREESTANDING) && (defined(__clang__) || defined(__GNUC__))
    const u32 saved = as<u32>(state.saved);
    __asm__ __volatile__("ldmxcsr %0" : : "m"(saved));
#elif !defined(KEEL_FREESTANDING)
    _mm_setcsr(as<u32>(state.saved));
#endif
#elif defined(KEEL_AUDIODEVICE_ARM64) && (defined(__clang__) || defined(__GNUC__))
    __asm__ __volatile__("msr fpcr, %0" : : "r"(state.saved));
#endif
}

static inline u64 f64_to_bits(f64 v) noexcept {
    u64 bits = 0;
    mem_copy(&bits, &v, sizeof(bits));
    return bits;
}

static inline f64 bits_to_f64(u64 bits) noexcept {
    f64 v = 0.0;
    mem_copy(&v, &bits, sizeof(v));
    return v;
}

static inline i32 clamp_i32_from_f64(f64 v, f64 lo, f64 hi) noexcept {
    if (is_nan(v)) return 0;
    if (v <= lo) return as<i32>(lo);
    if (v >= hi) return as<i32>(hi);
    return round_i32(v);
}

static inline i64 clamp_i64_from_f64(f64 v, f64 lo, f64 hi) noexcept {
    if (is_nan(v)) return 0;
    if (v <= lo) return as<i64>(lo);
    if (v >= hi) return as<i64>(hi);
    return round_i64(v);
}

static inline f64 read_sample_as_f64(const u8* ptr, SampleFormat fmt) noexcept {
    switch (fmt) {
    case SampleFormat::U8:
        return (as<f64>(ptr[0]) - 128.0) * (1.0 / 128.0);
    case SampleFormat::I8: {
        const i8 v = as<i8>(ptr[0]);
        return as<f64>(v) * (1.0 / 128.0);
    }
    case SampleFormat::I16: {
        i16 v = 0;
        mem_copy(&v, ptr, sizeof(v));
        return as<f64>(v) * (1.0 / 32768.0);
    }
    case SampleFormat::I24: {
        const u32 b0 = as<u32>(ptr[0]);
        const u32 b1 = as<u32>(ptr[1]);
        const u32 b2 = as<u32>(ptr[2]);
        u32 u = b0 | (b1 << 8u) | (b2 << 16u);
        if ((u & 0x00800000u) != 0) u |= 0xFF000000u;
        const i32 v = as<i32>(u);
        return as<f64>(v) * (1.0 / 8388608.0);
    }
    case SampleFormat::I32: {
        i32 v = 0;
        mem_copy(&v, ptr, sizeof(v));
        return as<f64>(v) * (1.0 / 2147483648.0);
    }
    case SampleFormat::F32: {
        f32 v = 0.0f;
        mem_copy(&v, ptr, sizeof(v));
        return as<f64>(v);
    }
    case SampleFormat::F64: {
        f64 v = 0.0;
        mem_copy(&v, ptr, sizeof(v));
        return v;
    }
    }
    return 0.0;
}

static inline void write_sample_from_f64(u8* ptr, SampleFormat fmt, f64 sample) noexcept {
    switch (fmt) {
    case SampleFormat::U8: {
        const i32 q = clamp_i32_from_f64(sample * 128.0 + 128.0, 0.0, 255.0);
        ptr[0] = as<u8>(q);
        return;
    }
    case SampleFormat::I8: {
        const i32 q = clamp_i32_from_f64(sample * 128.0, -128.0, 127.0);
        ptr[0] = as<u8>(as<i8>(q));
        return;
    }
    case SampleFormat::I16: {
        const i32 q = clamp_i32_from_f64(sample * 32768.0, -32768.0, 32767.0);
        const i16 v = as<i16>(q);
        mem_copy(ptr, &v, sizeof(v));
        return;
    }
    case SampleFormat::I24: {
        const i32 q = clamp_i32_from_f64(sample * 8388608.0, -8388608.0, 8388607.0);
        const u32 u = as<u32>(q);
        ptr[0] = as<u8>(u & 0xFFu);
        ptr[1] = as<u8>((u >> 8u) & 0xFFu);
        ptr[2] = as<u8>((u >> 16u) & 0xFFu);
        return;
    }
    case SampleFormat::I32: {
        const i64 q = clamp_i64_from_f64(sample * 2147483648.0, -2147483648.0, 2147483647.0);
        const i32 v = as<i32>(q);
        mem_copy(ptr, &v, sizeof(v));
        return;
    }
    case SampleFormat::F32: {
        const f32 v = as<f32>(sample);
        mem_copy(ptr, &v, sizeof(v));
        return;
    }
    case SampleFormat::F64: {
        mem_copy(ptr, &sample, sizeof(sample));
        return;
    }
    }
}

template <typename SampleT>
static void convert_planar_to_user_buf(const SampleT* const* src,
                                       u32 channels,
                                       u32 frames,
                                       UserSampleBuffer& dst) noexcept {
    if (channels == 0 || frames == 0) return;
    const usize elem_bytes = sample_format_bytes(dst.format);
    const bool same_native =
        (IsSame<SampleT, f32> && dst.format == SampleFormat::F32) ||
        (IsSame<SampleT, f64> && dst.format == SampleFormat::F64);

    if (dst.layout == ChannelLayout::Planar) {
        if (same_native) {
            for (u32 c = 0; c < channels; ++c) {
                if (src && src[c]) {
                    mem_copy(dst.planes[c], src[c], as<usize>(frames) * sizeof(SampleT));
                } else {
                    mem_zero(dst.planes[c], as<usize>(frames) * sizeof(SampleT));
                }
            }
            return;
        }
        for (u32 c = 0; c < channels; ++c) {
            u8* out_p = static_cast<u8*>(dst.planes[c]);
            const SampleT* in_p = (src && src[c]) ? src[c] : nullptr;
            if (!in_p) {
                mem_zero(out_p, as<usize>(frames) * elem_bytes);
                continue;
            }
            for (u32 f = 0; f < frames; ++f) {
                write_sample_from_f64(out_p + as<usize>(f) * elem_bytes, dst.format, as<f64>(in_p[f]));
            }
        }
        return;
    }

    u8* out_base = dst.raw;
    const usize frame_stride = as<usize>(channels) * elem_bytes;
    for (u32 f = 0; f < frames; ++f) {
        u8* row = out_base + as<usize>(f) * frame_stride;
        for (u32 c = 0; c < channels; ++c) {
            const f64 s = (src && src[c]) ? as<f64>(src[c][f]) : 0.0;
            write_sample_from_f64(row + as<usize>(c) * elem_bytes, dst.format, s);
        }
    }
}

template <typename SampleT>
static void convert_user_buf_to_planar(const UserSampleBuffer& src,
                                       u32 channels,
                                       u32 frames,
                                       SampleT* const* dst) noexcept {
    if (channels == 0 || frames == 0 || !dst) return;
    const usize elem_bytes = sample_format_bytes(src.format);
    const bool same_native =
        (IsSame<SampleT, f32> && src.format == SampleFormat::F32) ||
        (IsSame<SampleT, f64> && src.format == SampleFormat::F64);

    if (src.layout == ChannelLayout::Planar) {
        if (same_native) {
            for (u32 c = 0; c < channels; ++c) {
                if (dst[c]) {
                    mem_copy(dst[c], src.const_planes[c], as<usize>(frames) * sizeof(SampleT));
                }
            }
            return;
        }
        for (u32 c = 0; c < channels; ++c) {
            if (!dst[c]) continue;
            const u8* in_p = static_cast<const u8*>(src.const_planes[c]);
            SampleT* out_p = dst[c];
            for (u32 f = 0; f < frames; ++f) {
                out_p[f] = as<SampleT>(read_sample_as_f64(in_p + as<usize>(f) * elem_bytes, src.format));
            }
        }
        return;
    }

    const u8* in_base = src.raw;
    const usize frame_stride = as<usize>(channels) * elem_bytes;
    for (u32 f = 0; f < frames; ++f) {
        const u8* row = in_base + as<usize>(f) * frame_stride;
        for (u32 c = 0; c < channels; ++c) {
            if (dst[c]) {
                dst[c][f] = as<SampleT>(read_sample_as_f64(row + as<usize>(c) * elem_bytes, src.format));
            }
        }
    }
}

StreamRuntime::~StreamRuntime() noexcept {
    if (scratch_arena) {
        scratch_arena->~Arena();
        alloc->free_bytes(scratch_arena, sizeof(Arena), alignof(Arena));
        scratch_arena = nullptr;
    }
}

bool StreamRuntime::prepare_buffers(u32 max_backend_frames) noexcept {
    max_hw_frames = max(max_backend_frames, buffer_frames);
    high_precision_path = wants_f64_pipeline();
    const u32 user_cap = fixed_block_size ? buffer_frames : max_hw_frames;

    if (input_channels > 0) {
        if (!user_in.init(input_channels, user_cap, format, layout, alloc)) return false;
    }
    if (output_channels > 0) {
        if (!user_out.init(output_channels, user_cap, format, layout, alloc)) return false;
    }

    if (fixed_block_size) {
        const u32 fifo_cap = max(buffer_frames * 4u, max_hw_frames * 4u) + buffer_frames;
        if (input_channels > 0) {
            if (!stage_in.init(input_channels, buffer_frames, alloc)) return false;
            if (!in_fifo.init(input_channels, fifo_cap, alloc)) return false;
            if (high_precision_path) {
                if (!stage_in_f64.init(input_channels, buffer_frames, alloc)) return false;
                if (!in_fifo_f64.init(input_channels, fifo_cap, alloc)) return false;
            }
        }
        if (output_channels > 0) {
            if (!stage_out.init(output_channels, buffer_frames, alloc)) return false;
            if (!out_fifo.init(output_channels, fifo_cap, alloc)) return false;
            if (high_precision_path) {
                if (!stage_out_f64.init(output_channels, buffer_frames, alloc)) return false;
                if (!out_fifo_f64.init(output_channels, fifo_cap, alloc)) return false;
            }
        }
    }

    if (scratch_arena_bytes > 0 && !scratch_arena) {
        void* mem = alloc->try_alloc_bytes(sizeof(Arena), alignof(Arena));
        if (!mem) return false;
        scratch_arena = new (mem) Arena(scratch_arena_bytes, alloc);
        if (void* warm = scratch_arena->try_alloc(scratch_arena_bytes, kSimdAlign)) {
            mem_zero(warm, scratch_arena_bytes);
            scratch_arena->reset();
        } else {
            return false;
        }
    }

    reset_rt_state();
    return true;
}

void StreamRuntime::reset_rt_state() noexcept {
    in_fifo.clear();
    out_fifo.clear();
    in_fifo_f64.clear();
    out_fifo_f64.clear();
    duplex_primed = false;
    frames_processed.store(0, MemoryOrder::Relaxed);
    callback_count.store(0, MemoryOrder::Relaxed);
    input_overflows.store(0, MemoryOrder::Relaxed);
    output_underflows.store(0, MemoryOrder::Relaxed);
    clock_drifts.store(0, MemoryOrder::Relaxed);
    rt_alloc_violations.store(0, MemoryOrder::Relaxed);
    cpu_load_bits.store(0, MemoryOrder::Relaxed);
    peak_cpu_load_bits.store(0, MemoryOrder::Relaxed);
}

void StreamRuntime::record_xruns(StreamStatus status) noexcept {
    if (has_status(status, StreamStatus::InputOverflow)) {
        input_overflows.fetch_add(1, MemoryOrder::Relaxed);
    }
    if (has_status(status, StreamStatus::OutputUnderflow)) {
        output_underflows.fetch_add(1, MemoryOrder::Relaxed);
    }
    if (has_status(status, StreamStatus::ClockDrift)) {
        clock_drifts.fetch_add(1, MemoryOrder::Relaxed);
    }
}

void StreamRuntime::notify_error(Error err, StreamStatus status) noexcept {
    LockGuard<Mutex> lock(error_cb_mutex);
    if (error_callback) {
        error_callback(err, status);
    }
}

template <typename SampleT>
CallbackResult StreamRuntime::invoke_user_block_t(const SampleT* const* in_samples,
                                                  SampleT* const* out_samples,
                                                  u32 frames,
                                                  StreamStatus status,
                                                  u64 timestamp_ns) noexcept {
    if (frames == 0) return CallbackResult::Continue;

    const u64 t_start = monotonic_ns();
    DenormalState denorm{};
    if (flush_denormals) {
        denorm = enter_denormal_flush();
    }

    if (scratch_arena) {
        scratch_arena->reset();
    }

    const bool direct_planar =
        (layout == ChannelLayout::Planar) &&
        ((IsSame<SampleT, f32> && format == SampleFormat::F32) ||
         (IsSame<SampleT, f64> && format == SampleFormat::F64));

    ProcessContext ctx{};
    ctx.frame_count = frames;
    ctx.input_channels = input_channels;
    ctx.output_channels = output_channels;
    ctx.sample_rate = sample_rate;
    ctx.format = format;
    ctx.layout = layout;
    ctx.status = status;
    const u64 pos = frames_processed.load(MemoryOrder::Relaxed);
    ctx.frame_position = pos;
    ctx.stream_time_sec = (sample_rate > 0) ? (as<f64>(pos) / as<f64>(sample_rate)) : 0.0;
    ctx.timestamp_ns = (timestamp_ns != 0) ? timestamp_ns : t_start;
    ctx.scratch = scratch_arena;

    bool in_direct = false;
    bool out_direct = false;
    if (direct_planar) {
        if (input_channels > 0 && in_samples) {
            in_direct = true;
            for (u32 c = 0; c < input_channels; ++c) {
                if (!in_samples[c] || (reinterpret_cast<usize>(in_samples[c]) % kSimdAlign) != 0) {
                    in_direct = false;
                    break;
                }
            }
        }
        if (output_channels > 0 && out_samples) {
            out_direct = true;
            for (u32 c = 0; c < output_channels; ++c) {
                if (!out_samples[c] || (reinterpret_cast<usize>(out_samples[c]) % kSimdAlign) != 0) {
                    out_direct = false;
                    break;
                }
            }
        }
    }

    if (input_channels > 0) {
        if (in_direct) {
            ctx.m_input_planes = reinterpret_cast<const void* const*>(in_samples);
        } else {
            convert_planar_to_user_buf(in_samples, input_channels, frames, user_in);
            if (layout == ChannelLayout::Planar) {
                ctx.m_input_planes = user_in.const_planes;
            } else {
                ctx.m_input_interleaved = user_in.raw;
            }
        }
    }

    if (output_channels > 0) {
        if (out_direct) {
            for (u32 c = 0; c < output_channels; ++c) {
                mem_zero(out_samples[c], as<usize>(frames) * sizeof(SampleT));
            }
            ctx.m_output_planes = reinterpret_cast<void* const*>(out_samples);
        } else {
            if (layout == ChannelLayout::Planar) {
                const usize plane_bytes = as<usize>(frames) * sample_format_bytes(format);
                for (u32 c = 0; c < output_channels; ++c) {
                    mem_zero(user_out.planes[c], plane_bytes);
                }
                ctx.m_output_planes = user_out.planes;
            } else {
                const usize total_bytes = as<usize>(frames) * as<usize>(output_channels) * sample_format_bytes(format);
                mem_zero(user_out.raw, total_bytes);
                ctx.m_output_interleaved = user_out.raw;
            }
        }
    }

    CallbackResult res = CallbackResult::Continue;
    if (callback) {
        NoAllocScope rt_no_alloc(detect_rt_allocations);
        res = callback(ctx);
        const u32 alloc_viols = rt_no_alloc.violations();
        if (alloc_viols > 0u) [[unlikely]] {
            rt_alloc_violations.fetch_add(as<u64>(alloc_viols), MemoryOrder::Relaxed);
        }
    }

    if (output_channels > 0 && !out_direct) {
        convert_user_buf_to_planar(user_out, output_channels, frames, out_samples);
    }

    if (flush_denormals) {
        leave_denormal_flush(denorm);
    }

    const u64 t_end = monotonic_ns();
    frames_processed.fetch_add(frames, MemoryOrder::Relaxed);
    callback_count.fetch_add(1, MemoryOrder::Relaxed);

    if (sample_rate > 0 && t_end >= t_start) {
        const f64 elapsed_sec = as<f64>(t_end - t_start) * 1e-9;
        const f64 budget_sec = as<f64>(frames) / as<f64>(sample_rate);
        if (budget_sec > 0.0) {
            const f64 inst_load = elapsed_sec / budget_sec;
            const f64 prev_load = bits_to_f64(cpu_load_bits.load(MemoryOrder::Relaxed));
            const f64 smooth_load = (prev_load == 0.0) ? inst_load : (prev_load * 0.875 + inst_load * 0.125);
            cpu_load_bits.store(f64_to_bits(smooth_load), MemoryOrder::Relaxed);

            u64 peak_bits = peak_cpu_load_bits.load(MemoryOrder::Relaxed);
            while (inst_load > bits_to_f64(peak_bits)) {
                if (peak_cpu_load_bits.compare_exchange_weak(peak_bits, f64_to_bits(inst_load),
                                                             MemoryOrder::Relaxed, MemoryOrder::Relaxed)) {
                    break;
                }
            }
        }
    }

    return res;
}

template <typename SampleT>
CallbackResult StreamRuntime::process_hardware_planar_t(const SampleT* const* hw_in,
                                                        SampleT* const* hw_out,
                                                        u32 hw_frames,
                                                        StreamStatus status,
                                                        u64 timestamp_ns,
                                                        PlanarBuffer<SampleT>& st_in,
                                                        PlanarBuffer<SampleT>& st_out,
                                                        PlanarFifoT<SampleT>& i_fifo,
                                                        PlanarFifoT<SampleT>& o_fifo) noexcept {
    if (hw_frames == 0) return CallbackResult::Continue;
    record_xruns(status);

    // Fast path: fixed block size disabled, or hardware already matches exact user block size with empty FIFOs.
    if (!fixed_block_size || (hw_frames == buffer_frames && i_fifo.size() == 0 && o_fifo.size() == 0)) {
        const u32 cap = fixed_block_size ? buffer_frames : max_hw_frames;
        if (hw_frames <= cap) {
            return invoke_user_block_t(hw_in, hw_out, hw_frames, status, timestamp_ns);
        }
        u32 offset = 0;
        const SampleT* in_ptrs[kMaxChannels]{};
        SampleT* out_ptrs[kMaxChannels]{};
        while (offset < hw_frames) {
            const u32 chunk = min(cap, hw_frames - offset);
            for (u32 c = 0; c < input_channels; ++c) {
                in_ptrs[c] = (hw_in && hw_in[c]) ? (hw_in[c] + offset) : nullptr;
            }
            for (u32 c = 0; c < output_channels; ++c) {
                out_ptrs[c] = (hw_out && hw_out[c]) ? (hw_out[c] + offset) : nullptr;
            }
            const CallbackResult r = invoke_user_block_t(
                input_channels > 0 ? in_ptrs : nullptr,
                output_channels > 0 ? out_ptrs : nullptr,
                chunk,
                (offset == 0) ? status : StreamStatus::None,
                timestamp_ns);
            if (r != CallbackResult::Continue) {
                const u32 rem = hw_frames - (offset + chunk);
                if (rem > 0 && hw_out) {
                    for (u32 c = 0; c < output_channels; ++c) {
                        if (hw_out[c]) mem_zero(hw_out[c] + offset + chunk, as<usize>(rem) * sizeof(SampleT));
                    }
                }
                return r;
            }
            offset += chunk;
        }
        return CallbackResult::Continue;
    }

    const u32 B = buffer_frames;
    CallbackResult final_res = CallbackResult::Continue;

    if (input_channels > 0 && output_channels == 0) {
        const u32 pushed = i_fifo.push(hw_in, hw_frames);
        if (pushed < hw_frames) {
            status |= StreamStatus::InputOverflow;
            input_overflows.fetch_add(1, MemoryOrder::Relaxed);
        }
        StreamStatus blk_status = status;
        while (i_fifo.size() >= B) {
            keel::discard(i_fifo.pop(st_in.planes, B));
            final_res = invoke_user_block_t(st_in.planes, static_cast<SampleT* const*>(nullptr), B, blk_status,
                                            timestamp_ns);
            blk_status = StreamStatus::None;
            if (final_res != CallbackResult::Continue) break;
        }
        return final_res;
    }

    if (input_channels == 0 && output_channels > 0) {
        StreamStatus blk_status = status;
        while (o_fifo.size() < hw_frames) {
            final_res = invoke_user_block_t(static_cast<const SampleT* const*>(nullptr), st_out.planes, B, blk_status,
                                            timestamp_ns);
            blk_status = StreamStatus::None;
            keel::discard(o_fifo.push(st_out.planes, B));
            if (final_res != CallbackResult::Continue) break;
        }
        const u32 popped = o_fifo.pop(hw_out, hw_frames);
        if (popped < hw_frames && hw_out) {
            for (u32 c = 0; c < output_channels; ++c) {
                if (hw_out[c]) mem_zero(hw_out[c] + popped, as<usize>(hw_frames - popped) * sizeof(SampleT));
            }
        }
        return final_res;
    }

    // Full-duplex fixed block adaptation
    const u32 pushed = i_fifo.push(hw_in, hw_frames);
    if (pushed < hw_frames) {
        status |= StreamStatus::InputOverflow;
        input_overflows.fetch_add(1, MemoryOrder::Relaxed);
    }

    StreamStatus blk_status = status;
    while (i_fifo.size() >= B) {
        keel::discard(i_fifo.pop(st_in.planes, B));
        final_res = invoke_user_block_t(st_in.planes, st_out.planes, B, blk_status, timestamp_ns);
        blk_status = StreamStatus::None;
        keel::discard(o_fifo.push(st_out.planes, B));
        if (final_res != CallbackResult::Continue) break;
    }

    if (!duplex_primed) {
        if (o_fifo.size() >= hw_frames && (i_fifo.size() + o_fifo.size() >= hw_frames + B - 1u)) {
            duplex_primed = true;
        } else {
            if (hw_out) {
                for (u32 c = 0; c < output_channels; ++c) {
                    if (hw_out[c]) mem_zero(hw_out[c], as<usize>(hw_frames) * sizeof(SampleT));
                }
            }
            return final_res;
        }
    }

    const u32 popped = o_fifo.pop(hw_out, hw_frames);
    if (popped < hw_frames) {
        output_underflows.fetch_add(1, MemoryOrder::Relaxed);
        if (hw_out) {
            for (u32 c = 0; c < output_channels; ++c) {
                if (hw_out[c]) mem_zero(hw_out[c] + popped, as<usize>(hw_frames - popped) * sizeof(SampleT));
            }
        }
    }
    return final_res;
}

CallbackResult StreamRuntime::process_hardware_f32_planar(const f32* const* hw_in,
                                                          f32* const* hw_out,
                                                          u32 hw_frames,
                                                          StreamStatus status,
                                                          u64 timestamp_ns) noexcept {
    return process_hardware_planar_t<f32>(hw_in, hw_out, hw_frames, status, timestamp_ns, stage_in, stage_out, in_fifo,
                                          out_fifo);
}

CallbackResult StreamRuntime::process_hardware_f64_planar(const f64* const* hw_in,
                                                          f64* const* hw_out,
                                                          u32 hw_frames,
                                                          StreamStatus status,
                                                          u64 timestamp_ns) noexcept {
    return process_hardware_planar_t<f64>(hw_in, hw_out, hw_frames, status, timestamp_ns, stage_in_f64, stage_out_f64,
                                          in_fifo_f64, out_fifo_f64);
}

} // namespace detail

// ============================================================================
// DeviceInfo & ChannelInfo clone
// ============================================================================

ChannelInfo ChannelInfo::clone(Allocator* alloc) const {
    ChannelInfo copy(alloc);
    copy.index = index;
    copy.group = group;
    copy.is_input = is_input;
    copy.name = name.clone(alloc);
    return copy;
}

DeviceInfo DeviceInfo::clone(Allocator* alloc) const {
    Allocator* dst = alloc ? alloc : id.allocator();
    DeviceInfo copy(dst);
    copy.id = id.clone(dst);
    copy.name = name.clone(dst);
    copy.backend = backend;
    copy.input_channels = input_channels;
    copy.output_channels = output_channels;
    copy.duplex_channels = duplex_channels;
    copy.is_default_input = is_default_input;
    copy.is_default_output = is_default_output;
    copy.supports_exclusive = supports_exclusive;
    copy.supports_loopback = supports_loopback;
    copy.preferred_sample_rate = preferred_sample_rate;
    copy.min_buffer_frames = min_buffer_frames;
    copy.max_buffer_frames = max_buffer_frames;
    copy.preferred_buffer_frames = preferred_buffer_frames;
    copy.native_formats_mask = native_formats_mask;
    copy.sample_rates.reserve(sample_rates.size());
    for (usize i = 0; i < sample_rates.size(); ++i) {
        copy.sample_rates.push_back(sample_rates[i]);
    }
    copy.input_channel_info.reserve(input_channel_info.size());
    for (usize i = 0; i < input_channel_info.size(); ++i) {
        copy.input_channel_info.push_back(input_channel_info[i].clone(dst));
    }
    copy.output_channel_info.reserve(output_channel_info.size());
    for (usize i = 0; i < output_channel_info.size(); ++i) {
        copy.output_channel_info.push_back(output_channel_info[i].clone(dst));
    }
    return copy;
}

// ============================================================================
// Sample Format Conversion Utilities (f64 intermediate for full 32/53-bit fidelity)
// ============================================================================

namespace detail {

void convert_from_f32_planar_raw(const f32* const* src_planes,
                                 u32 channels,
                                 u32 frames,
                                 void* dst,
                                 SampleFormat dst_format,
                                 ChannelLayout dst_layout) noexcept {
    if (!dst || channels == 0 || frames == 0) return;
    const usize elem_bytes = sample_format_bytes(dst_format);
    if (dst_layout == ChannelLayout::Planar) {
        void* const* dst_planes = static_cast<void* const*>(dst);
        if (dst_format == SampleFormat::F32) {
            for (u32 c = 0; c < channels; ++c) {
                if (!dst_planes[c]) continue;
                if (src_planes && src_planes[c]) {
                    mem_copy(dst_planes[c], src_planes[c], as<usize>(frames) * sizeof(f32));
                } else {
                    mem_zero(dst_planes[c], as<usize>(frames) * sizeof(f32));
                }
            }
            return;
        }
        for (u32 c = 0; c < channels; ++c) {
            if (!dst_planes[c]) continue;
            u8* out_p = static_cast<u8*>(dst_planes[c]);
            const f32* in_p = (src_planes && src_planes[c]) ? src_planes[c] : nullptr;
            if (!in_p) {
                mem_zero(out_p, as<usize>(frames) * elem_bytes);
                continue;
            }
            for (u32 f = 0; f < frames; ++f) {
                write_sample_from_f64(out_p + as<usize>(f) * elem_bytes, dst_format, as<f64>(in_p[f]));
            }
        }
        return;
    }

    u8* out_base = static_cast<u8*>(dst);
    const usize frame_stride = as<usize>(channels) * elem_bytes;
    for (u32 f = 0; f < frames; ++f) {
        u8* row = out_base + as<usize>(f) * frame_stride;
        for (u32 c = 0; c < channels; ++c) {
            const f64 s = (src_planes && src_planes[c]) ? as<f64>(src_planes[c][f]) : 0.0;
            write_sample_from_f64(row + as<usize>(c) * elem_bytes, dst_format, s);
        }
    }
}

void convert_to_f32_planar_raw(const void* src,
                               SampleFormat src_format,
                               ChannelLayout src_layout,
                               u32 channels,
                               u32 frames,
                               f32* const* dst_planes) noexcept {
    if (!src || !dst_planes || channels == 0 || frames == 0) return;
    const usize elem_bytes = sample_format_bytes(src_format);
    if (src_layout == ChannelLayout::Planar) {
        const void* const* src_planes = static_cast<const void* const*>(src);
        if (src_format == SampleFormat::F32) {
            for (u32 c = 0; c < channels; ++c) {
                if (!dst_planes[c]) continue;
                if (src_planes[c]) {
                    mem_copy(dst_planes[c], src_planes[c], as<usize>(frames) * sizeof(f32));
                } else {
                    mem_zero(dst_planes[c], as<usize>(frames) * sizeof(f32));
                }
            }
            return;
        }
        for (u32 c = 0; c < channels; ++c) {
            if (!dst_planes[c]) continue;
            if (!src_planes[c]) {
                mem_zero(dst_planes[c], as<usize>(frames) * sizeof(f32));
                continue;
            }
            const u8* in_p = static_cast<const u8*>(src_planes[c]);
            for (u32 f = 0; f < frames; ++f) {
                dst_planes[c][f] = as<f32>(read_sample_as_f64(in_p + as<usize>(f) * elem_bytes, src_format));
            }
        }
        return;
    }

    const u8* in_base = static_cast<const u8*>(src);
    const usize frame_stride = as<usize>(channels) * elem_bytes;
    for (u32 f = 0; f < frames; ++f) {
        const u8* row = in_base + as<usize>(f) * frame_stride;
        for (u32 c = 0; c < channels; ++c) {
            if (dst_planes[c]) {
                dst_planes[c][f] = as<f32>(read_sample_as_f64(row + as<usize>(c) * elem_bytes, src_format));
            }
        }
    }
}

} // namespace detail

Error convert_from_f32_planar_to_interleaved(ArrayRef<ArrayRef<f32>> src_planes,
                                             SampleFormat dst_format,
                                             u32 channels,
                                             u32 frames,
                                             MutByteRef dst) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize dst_eb = sample_format_bytes(dst_format);
    if (dst_eb == 0 || src_planes.size() < channels) return Error(ErrorCode::InvalidArgument);
    const usize total_bytes = as<usize>(channels) * as<usize>(frames) * dst_eb;
    if (dst.size() < total_bytes) return Error(ErrorCode::InvalidArgument);

    for (u32 c = 0; c < channels; ++c) {
        if (!src_planes[c].empty() && src_planes[c].size() < frames) {
            return Error(ErrorCode::InvalidArgument);
        }
    }

    u8* out_base = dst.data();
    const usize frame_stride = as<usize>(channels) * dst_eb;
    for (u32 f = 0; f < frames; ++f) {
        u8* row = out_base + as<usize>(f) * frame_stride;
        for (u32 c = 0; c < channels; ++c) {
            const f64 s = src_planes[c].empty() ? 0.0 : as<f64>(src_planes[c][f]);
            detail::write_sample_from_f64(row + as<usize>(c) * dst_eb, dst_format, s);
        }
    }
    return Error::ok();
}

Error convert_from_f32_planar_to_planar(ArrayRef<ArrayRef<f32>> src_planes,
                                        SampleFormat dst_format,
                                        u32 channels,
                                        u32 frames,
                                        ArrayRef<MutByteRef> dst_planes) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize dst_eb = sample_format_bytes(dst_format);
    if (dst_eb == 0 || src_planes.size() < channels || dst_planes.size() < channels) {
        return Error(ErrorCode::InvalidArgument);
    }
    const usize plane_bytes = as<usize>(frames) * dst_eb;
    for (u32 c = 0; c < channels; ++c) {
        if ((!src_planes[c].empty() && src_planes[c].size() < frames) || dst_planes[c].size() < plane_bytes) {
            return Error(ErrorCode::InvalidArgument);
        }
    }

    if (dst_format == SampleFormat::F32) {
        for (u32 c = 0; c < channels; ++c) {
            if (!src_planes[c].empty()) {
                mem_copy(dst_planes[c].data(), src_planes[c].data(), plane_bytes);
            } else {
                mem_zero(dst_planes[c].data(), plane_bytes);
            }
        }
        return Error::ok();
    }

    for (u32 c = 0; c < channels; ++c) {
        u8* out_p = dst_planes[c].data();
        if (src_planes[c].empty()) {
            mem_zero(out_p, plane_bytes);
            continue;
        }
        const f32* in_p = src_planes[c].data();
        for (u32 f = 0; f < frames; ++f) {
            detail::write_sample_from_f64(out_p + as<usize>(f) * dst_eb, dst_format, as<f64>(in_p[f]));
        }
    }
    return Error::ok();
}

Error convert_interleaved_to_f32_planar(ByteRef src,
                                        SampleFormat src_format,
                                        u32 channels,
                                        u32 frames,
                                        ArrayRef<MutArrayRef<f32>> dst_planes) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize src_eb = sample_format_bytes(src_format);
    if (src_eb == 0 || dst_planes.size() < channels) return Error(ErrorCode::InvalidArgument);
    const usize total_bytes = as<usize>(channels) * as<usize>(frames) * src_eb;
    if (src.size() < total_bytes) return Error(ErrorCode::InvalidArgument);
    for (u32 c = 0; c < channels; ++c) {
        if (!dst_planes[c].empty() && dst_planes[c].size() < frames) {
            return Error(ErrorCode::InvalidArgument);
        }
    }

    const u8* in_base = src.data();
    const usize frame_stride = as<usize>(channels) * src_eb;
    for (u32 f = 0; f < frames; ++f) {
        const u8* row = in_base + as<usize>(f) * frame_stride;
        for (u32 c = 0; c < channels; ++c) {
            if (!dst_planes[c].empty()) {
                dst_planes[c][f] = as<f32>(detail::read_sample_as_f64(row + as<usize>(c) * src_eb, src_format));
            }
        }
    }
    return Error::ok();
}

Error convert_planar_to_f32_planar(ArrayRef<ByteRef> src_planes,
                                   SampleFormat src_format,
                                   u32 channels,
                                   u32 frames,
                                   ArrayRef<MutArrayRef<f32>> dst_planes) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize src_eb = sample_format_bytes(src_format);
    if (src_eb == 0 || src_planes.size() < channels || dst_planes.size() < channels) {
        return Error(ErrorCode::InvalidArgument);
    }
    const usize plane_bytes = as<usize>(frames) * src_eb;
    for (u32 c = 0; c < channels; ++c) {
        if ((!src_planes[c].empty() && src_planes[c].size() < plane_bytes) ||
            (!dst_planes[c].empty() && dst_planes[c].size() < frames)) {
            return Error(ErrorCode::InvalidArgument);
        }
    }

    if (src_format == SampleFormat::F32) {
        for (u32 c = 0; c < channels; ++c) {
            if (dst_planes[c].empty()) continue;
            if (!src_planes[c].empty()) {
                mem_copy(dst_planes[c].data(), src_planes[c].data(), plane_bytes);
            } else {
                mem_zero(dst_planes[c].data(), plane_bytes);
            }
        }
        return Error::ok();
    }

    for (u32 c = 0; c < channels; ++c) {
        if (dst_planes[c].empty()) continue;
        if (src_planes[c].empty()) {
            mem_zero(dst_planes[c].data(), as<usize>(frames) * sizeof(f32));
            continue;
        }
        const u8* in_p = src_planes[c].data();
        for (u32 f = 0; f < frames; ++f) {
            dst_planes[c][f] = as<f32>(detail::read_sample_as_f64(in_p + as<usize>(f) * src_eb, src_format));
        }
    }
    return Error::ok();
}

Error convert_samples_interleaved(ByteRef src,
                                  SampleFormat src_format,
                                  SampleFormat dst_format,
                                  u32 channels,
                                  u32 frames,
                                  MutByteRef dst) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize src_eb = sample_format_bytes(src_format);
    const usize dst_eb = sample_format_bytes(dst_format);
    if (src_eb == 0 || dst_eb == 0) return Error(ErrorCode::InvalidArgument);
    const usize count = as<usize>(channels) * as<usize>(frames);
    if (src.size() < count * src_eb || dst.size() < count * dst_eb) {
        return Error(ErrorCode::InvalidArgument);
    }
    if (src_format == dst_format) {
        mem_copy(dst.data(), src.data(), count * src_eb);
        return Error::ok();
    }
    const u8* in_p = src.data();
    u8* out_p = dst.data();
    for (usize i = 0; i < count; ++i) {
        const f64 s = detail::read_sample_as_f64(in_p + i * src_eb, src_format);
        detail::write_sample_from_f64(out_p + i * dst_eb, dst_format, s);
    }
    return Error::ok();
}

Error convert_samples_planar(ArrayRef<ByteRef> src_planes,
                             SampleFormat src_format,
                             SampleFormat dst_format,
                             u32 channels,
                             u32 frames,
                             ArrayRef<MutByteRef> dst_planes) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize src_eb = sample_format_bytes(src_format);
    const usize dst_eb = sample_format_bytes(dst_format);
    if (src_eb == 0 || dst_eb == 0 || src_planes.size() < channels || dst_planes.size() < channels) {
        return Error(ErrorCode::InvalidArgument);
    }
    for (u32 c = 0; c < channels; ++c) {
        if (src_planes[c].size() < as<usize>(frames) * src_eb ||
            dst_planes[c].size() < as<usize>(frames) * dst_eb) {
            return Error(ErrorCode::InvalidArgument);
        }
    }
    if (src_format == dst_format) {
        for (u32 c = 0; c < channels; ++c) {
            mem_copy(dst_planes[c].data(), src_planes[c].data(), as<usize>(frames) * src_eb);
        }
        return Error::ok();
    }
    for (u32 c = 0; c < channels; ++c) {
        const u8* in_p = src_planes[c].data();
        u8* out_p = dst_planes[c].data();
        for (u32 f = 0; f < frames; ++f) {
            const f64 s = detail::read_sample_as_f64(in_p + as<usize>(f) * src_eb, src_format);
            detail::write_sample_from_f64(out_p + as<usize>(f) * dst_eb, dst_format, s);
        }
    }
    return Error::ok();
}

Error convert_samples_planar_to_interleaved(ArrayRef<ByteRef> src_planes,
                                            SampleFormat src_format,
                                            SampleFormat dst_format,
                                            u32 channels,
                                            u32 frames,
                                            MutByteRef dst) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize src_eb = sample_format_bytes(src_format);
    const usize dst_eb = sample_format_bytes(dst_format);
    if (src_eb == 0 || dst_eb == 0 || src_planes.size() < channels) {
        return Error(ErrorCode::InvalidArgument);
    }
    if (dst.size() < as<usize>(channels) * as<usize>(frames) * dst_eb) {
        return Error(ErrorCode::InvalidArgument);
    }
    for (u32 c = 0; c < channels; ++c) {
        if (src_planes[c].size() < as<usize>(frames) * src_eb) {
            return Error(ErrorCode::InvalidArgument);
        }
    }
    u8* dst_inter = dst.data();
    for (u32 f = 0; f < frames; ++f) {
        for (u32 c = 0; c < channels; ++c) {
            const u8* sp = src_planes[c].data() + as<usize>(f) * src_eb;
            u8* dp = dst_inter + (as<usize>(f) * as<usize>(channels) + as<usize>(c)) * dst_eb;
            detail::write_sample_from_f64(dp, dst_format, detail::read_sample_as_f64(sp, src_format));
        }
    }
    return Error::ok();
}

Error convert_samples_interleaved_to_planar(ByteRef src,
                                            SampleFormat src_format,
                                            SampleFormat dst_format,
                                            u32 channels,
                                            u32 frames,
                                            ArrayRef<MutByteRef> dst_planes) noexcept {
    if (channels == 0 || frames == 0) return Error::ok();
    const usize src_eb = sample_format_bytes(src_format);
    const usize dst_eb = sample_format_bytes(dst_format);
    if (src_eb == 0 || dst_eb == 0 || dst_planes.size() < channels) {
        return Error(ErrorCode::InvalidArgument);
    }
    if (src.size() < as<usize>(channels) * as<usize>(frames) * src_eb) {
        return Error(ErrorCode::InvalidArgument);
    }
    for (u32 c = 0; c < channels; ++c) {
        if (dst_planes[c].size() < as<usize>(frames) * dst_eb) {
            return Error(ErrorCode::InvalidArgument);
        }
    }
    const u8* src_inter = src.data();
    for (u32 f = 0; f < frames; ++f) {
        for (u32 c = 0; c < channels; ++c) {
            const u8* sp = src_inter + (as<usize>(f) * as<usize>(channels) + as<usize>(c)) * src_eb;
            u8* dp = dst_planes[c].data() + as<usize>(f) * dst_eb;
            detail::write_sample_from_f64(dp, dst_format, detail::read_sample_as_f64(sp, src_format));
        }
    }
    return Error::ok();
}

// ============================================================================
// AudioRingBuffer (Lock-free SPSC Multichannel f32)
// ============================================================================

AudioRingBuffer::~AudioRingBuffer() noexcept {
    if (m_data && m_alloc) {
        const usize bytes = as<usize>(m_channels) * as<usize>(m_capacity) * sizeof(f32);
        m_alloc->free_bytes(m_data, bytes, kSimdAlign);
    }
    m_data = nullptr;
    m_channels = 0;
    m_capacity = 0;
    m_mask = 0;
}

AudioRingBuffer::AudioRingBuffer(AudioRingBuffer&& other) noexcept
    : m_alloc(other.m_alloc),
      m_data(other.m_data),
      m_channels(other.m_channels),
      m_capacity(other.m_capacity),
      m_mask(other.m_mask),
      m_write_pos(other.m_write_pos.load(MemoryOrder::Relaxed)),
      m_read_pos(other.m_read_pos.load(MemoryOrder::Relaxed)) {
    other.m_alloc = nullptr;
    other.m_data = nullptr;
    other.m_channels = 0;
    other.m_capacity = 0;
    other.m_mask = 0;
    other.m_write_pos.store(0, MemoryOrder::Relaxed);
    other.m_read_pos.store(0, MemoryOrder::Relaxed);
}

AudioRingBuffer& AudioRingBuffer::operator=(AudioRingBuffer&& other) noexcept {
    if (this != &other) {
        if (m_data && m_alloc) {
            const usize bytes = as<usize>(m_channels) * as<usize>(m_capacity) * sizeof(f32);
            m_alloc->free_bytes(m_data, bytes, kSimdAlign);
        }
        m_alloc = other.m_alloc;
        m_data = other.m_data;
        m_channels = other.m_channels;
        m_capacity = other.m_capacity;
        m_mask = other.m_mask;
        m_write_pos.store(other.m_write_pos.load(MemoryOrder::Relaxed), MemoryOrder::Relaxed);
        m_read_pos.store(other.m_read_pos.load(MemoryOrder::Relaxed), MemoryOrder::Relaxed);

        other.m_alloc = nullptr;
        other.m_data = nullptr;
        other.m_channels = 0;
        other.m_capacity = 0;
        other.m_mask = 0;
        other.m_write_pos.store(0, MemoryOrder::Relaxed);
        other.m_read_pos.store(0, MemoryOrder::Relaxed);
    }
    return *this;
}

Result<AudioRingBuffer> AudioRingBuffer::create(u32 channels, u32 min_capacity_frames, Allocator* alloc) {
    if (channels == 0 || channels > kMaxChannels || min_capacity_frames == 0) {
        return Error(ErrorCode::InvalidArgument);
    }
    const u64 cap64 = bit_ceil(as<u64>(max(min_capacity_frames, 16u)));
    if (cap64 == 0 || cap64 > as<u64>(Limits<u32>::kMax)) {
        return Error(ErrorCode::OutOfRange);
    }
    const u32 cap = as<u32>(cap64);
    Allocator* a = alloc ? alloc : default_allocator();
    const usize bytes = as<usize>(channels) * as<usize>(cap) * sizeof(f32);
    f32* ptr = static_cast<f32*>(a->try_alloc_bytes(bytes, kSimdAlign));
    if (!ptr) {
        return Error(ErrorCode::Overflow);
    }
    mem_zero(ptr, bytes);

    AudioRingBuffer rb;
    rb.m_alloc = a;
    rb.m_data = ptr;
    rb.m_channels = channels;
    rb.m_capacity = cap;
    rb.m_mask = cap - 1u;
    return rb;
}

u32 AudioRingBuffer::available_read() const noexcept {
    if (!m_data) return 0;
    const u64 w = m_write_pos.load(MemoryOrder::Acquire);
    const u64 r = m_read_pos.load(MemoryOrder::Acquire);
    return (w >= r) ? as<u32>(w - r) : 0u;
}

u32 AudioRingBuffer::available_write() const noexcept {
    if (!m_data) return 0;
    const u64 w = m_write_pos.load(MemoryOrder::Acquire);
    const u64 r = m_read_pos.load(MemoryOrder::Acquire);
    const u64 used = (w >= r) ? (w - r) : 0ULL;
    return (used < m_capacity) ? as<u32>(as<u64>(m_capacity) - used) : 0u;
}

void AudioRingBuffer::clear() noexcept {
    m_read_pos.store(m_write_pos.load(MemoryOrder::Acquire), MemoryOrder::Release);
}

u32 AudioRingBuffer::write_planar(ArrayRef<ArrayRef<f32>> channels, u32 frames) noexcept {
    if (!m_data || frames == 0) return 0;
    if (!channels.empty()) {
        if (channels.size() < m_channels) return 0;
        for (u32 c = 0; c < m_channels; ++c) {
            if (!channels[c].empty()) {
                frames = min(frames, as<u32>(channels[c].size()));
            }
        }
        if (frames == 0) return 0;
    }

    const u64 w = m_write_pos.load(MemoryOrder::Relaxed);
    const u64 r = m_read_pos.load(MemoryOrder::Acquire);
    const u32 avail = as<u32>(as<u64>(m_capacity) - (w - r));
    const u32 to_write = min(frames, avail);
    if (to_write == 0) return 0;

    const u32 idx = as<u32>(w) & m_mask;
    const u32 first = min(to_write, m_capacity - idx);
    const u32 second = to_write - first;

    for (u32 c = 0; c < m_channels; ++c) {
        f32* dst = m_data + as<usize>(c) * as<usize>(m_capacity);
        if (!channels.empty() && !channels[c].empty()) {
            mem_copy(dst + idx, channels[c].data(), as<usize>(first) * sizeof(f32));
            if (second > 0) {
                mem_copy(dst, channels[c].data() + first, as<usize>(second) * sizeof(f32));
            }
        } else {
            mem_zero(dst + idx, as<usize>(first) * sizeof(f32));
            if (second > 0) {
                mem_zero(dst, as<usize>(second) * sizeof(f32));
            }
        }
    }

    m_write_pos.store(w + to_write, MemoryOrder::Release);
    return to_write;
}

u32 AudioRingBuffer::write_interleaved(ArrayRef<f32> samples, u32 frames) noexcept {
    if (!m_data || frames == 0 || m_channels == 0) return 0;
    if (!samples.empty()) {
        frames = min(frames, as<u32>(samples.size() / as<usize>(m_channels)));
        if (frames == 0) return 0;
    }

    const u64 w = m_write_pos.load(MemoryOrder::Relaxed);
    const u64 r = m_read_pos.load(MemoryOrder::Acquire);
    const u32 avail = as<u32>(as<u64>(m_capacity) - (w - r));
    const u32 to_write = min(frames, avail);
    if (to_write == 0) return 0;

    const f32* data = samples.empty() ? nullptr : samples.data();
    for (u32 f = 0; f < to_write; ++f) {
        const u32 idx = as<u32>(w + f) & m_mask;
        for (u32 c = 0; c < m_channels; ++c) {
            m_data[as<usize>(c) * as<usize>(m_capacity) + idx] =
                data ? data[as<usize>(f) * as<usize>(m_channels) + c] : 0.0f;
        }
    }

    m_write_pos.store(w + to_write, MemoryOrder::Release);
    return to_write;
}

u32 AudioRingBuffer::read_planar(u32 frames, ArrayRef<MutArrayRef<f32>> out_channels) noexcept {
    if (!m_data || frames == 0) return 0;
    if (!out_channels.empty()) {
        if (out_channels.size() < m_channels) return 0;
        for (u32 c = 0; c < m_channels; ++c) {
            if (!out_channels[c].empty()) {
                frames = min(frames, as<u32>(out_channels[c].size()));
            }
        }
        if (frames == 0) return 0;
    }

    const u64 r = m_read_pos.load(MemoryOrder::Relaxed);
    const u64 w = m_write_pos.load(MemoryOrder::Acquire);
    const u32 avail = as<u32>(w - r);
    const u32 to_read = min(frames, avail);
    if (to_read == 0) return 0;

    const u32 idx = as<u32>(r) & m_mask;
    const u32 first = min(to_read, m_capacity - idx);
    const u32 second = to_read - first;

    for (u32 c = 0; c < m_channels; ++c) {
        if (out_channels.empty() || out_channels[c].empty()) continue;
        const f32* src = m_data + as<usize>(c) * as<usize>(m_capacity);
        mem_copy(out_channels[c].data(), src + idx, as<usize>(first) * sizeof(f32));
        if (second > 0) {
            mem_copy(out_channels[c].data() + first, src, as<usize>(second) * sizeof(f32));
        }
    }

    m_read_pos.store(r + to_read, MemoryOrder::Release);
    return to_read;
}

u32 AudioRingBuffer::read_interleaved(u32 frames, MutArrayRef<f32> out_samples) noexcept {
    if (!m_data || frames == 0 || m_channels == 0) return 0;
    if (!out_samples.empty()) {
        frames = min(frames, as<u32>(out_samples.size() / as<usize>(m_channels)));
        if (frames == 0) return 0;
    }

    const u64 r = m_read_pos.load(MemoryOrder::Relaxed);
    const u64 w = m_write_pos.load(MemoryOrder::Acquire);
    const u32 avail = as<u32>(w - r);
    const u32 to_read = min(frames, avail);
    if (to_read == 0) return 0;

    if (!out_samples.empty()) {
        f32* data = out_samples.data();
        for (u32 f = 0; f < to_read; ++f) {
            const u32 idx = as<u32>(r + f) & m_mask;
            for (u32 c = 0; c < m_channels; ++c) {
                data[as<usize>(f) * as<usize>(m_channels) + c] =
                    m_data[as<usize>(c) * as<usize>(m_capacity) + idx];
            }
        }
    }

    m_read_pos.store(r + to_read, MemoryOrder::Release);
    return to_read;
}

u32 AudioRingBuffer::discard(u32 frames) noexcept {
    if (!m_data || frames == 0) return 0;
    const u64 r = m_read_pos.load(MemoryOrder::Relaxed);
    const u64 w = m_write_pos.load(MemoryOrder::Acquire);
    const u32 avail = as<u32>(w - r);
    const u32 to_drop = min(frames, avail);
    if (to_drop > 0) {
        m_read_pos.store(r + to_drop, MemoryOrder::Release);
    }
    return to_drop;
}

// ============================================================================
// AudioStream::Impl & AudioContext::Impl
// ============================================================================

struct AudioStream::Impl {
    Allocator* alloc = nullptr;
    const detail::BackendOps* ops = nullptr;
    void* backend_stream = nullptr;
    detail::StreamRuntime rt;
};

struct AudioContext::Impl {
    Allocator* alloc = nullptr;
    const detail::BackendOps* ops = nullptr;
    void* backend_ctx = nullptr;
};

// ============================================================================
// AudioStream
// ============================================================================

AudioStream::~AudioStream() noexcept { close(); }

AudioStream::AudioStream(AudioStream&& other) noexcept : m_impl(other.m_impl) { other.m_impl = nullptr; }

AudioStream& AudioStream::operator=(AudioStream&& other) noexcept {
    if (this != &other) {
        close();
        m_impl = other.m_impl;
        other.m_impl = nullptr;
    }
    return *this;
}

Error AudioStream::start() noexcept {
    if (!m_impl || !m_impl->ops || !m_impl->backend_stream) return Error(ErrorCode::InvalidArgument);
    const StreamState cur = m_impl->rt.state.load(MemoryOrder::Acquire);
    if (cur == StreamState::Running) return Error::ok();
    if (cur == StreamState::Closed) return Error(ErrorCode::InvalidArgument);
    return m_impl->ops->start_stream(m_impl->backend_stream);
}

Error AudioStream::stop() noexcept {
    if (!m_impl || !m_impl->ops || !m_impl->backend_stream) return Error(ErrorCode::InvalidArgument);
    const StreamState cur = m_impl->rt.state.load(MemoryOrder::Acquire);
    if (cur == StreamState::Stopped || cur == StreamState::Closed) return Error::ok();
    return m_impl->ops->stop_stream(m_impl->backend_stream);
}

Error AudioStream::abort() noexcept {
    if (!m_impl || !m_impl->ops || !m_impl->backend_stream) return Error(ErrorCode::InvalidArgument);
    const StreamState cur = m_impl->rt.state.load(MemoryOrder::Acquire);
    if (cur == StreamState::Stopped || cur == StreamState::Closed) return Error::ok();
    return m_impl->ops->abort_stream(m_impl->backend_stream);
}

void AudioStream::close() noexcept {
    if (!m_impl) return;
    if (m_impl->ops && m_impl->backend_stream) {
        if (m_impl->rt.state.load(MemoryOrder::Acquire) == StreamState::Running) {
            keel::discard(m_impl->ops->abort_stream(m_impl->backend_stream));
        }
        m_impl->ops->close_stream(m_impl->backend_stream, m_impl->alloc);
        m_impl->backend_stream = nullptr;
    }
    m_impl->rt.state.store(StreamState::Closed, MemoryOrder::Release);
    Allocator* a = m_impl->alloc;
    m_impl->~Impl();
    a->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
    m_impl = nullptr;
}

bool AudioStream::is_open() const noexcept {
    return m_impl != nullptr && m_impl->rt.state.load(MemoryOrder::Acquire) != StreamState::Closed;
}

bool AudioStream::is_running() const noexcept {
    return m_impl != nullptr && m_impl->rt.state.load(MemoryOrder::Acquire) == StreamState::Running;
}

StreamState AudioStream::state() const noexcept {
    return m_impl ? m_impl->rt.state.load(MemoryOrder::Acquire) : StreamState::Closed;
}

Backend AudioStream::backend() const noexcept { return m_impl ? m_impl->rt.backend : Backend::Auto; }
u32 AudioStream::sample_rate() const noexcept { return m_impl ? m_impl->rt.sample_rate : 0; }
u32 AudioStream::buffer_frames() const noexcept { return m_impl ? m_impl->rt.buffer_frames : 0; }
u32 AudioStream::input_channels() const noexcept { return m_impl ? m_impl->rt.input_channels : 0; }
u32 AudioStream::output_channels() const noexcept { return m_impl ? m_impl->rt.output_channels : 0; }
SampleFormat AudioStream::format() const noexcept { return m_impl ? m_impl->rt.format : SampleFormat::F32; }
ChannelLayout AudioStream::layout() const noexcept { return m_impl ? m_impl->rt.layout : ChannelLayout::Planar; }

StreamMetrics AudioStream::metrics() const noexcept {
    StreamMetrics m{};
    if (!m_impl) return m;
    const auto& rt = m_impl->rt;
    m.frames_processed = rt.frames_processed.load(MemoryOrder::Relaxed);
    m.callback_count = rt.callback_count.load(MemoryOrder::Relaxed);
    m.input_overflows = rt.input_overflows.load(MemoryOrder::Relaxed);
    m.output_underflows = rt.output_underflows.load(MemoryOrder::Relaxed);
    m.clock_drifts = rt.clock_drifts.load(MemoryOrder::Relaxed);
    m.rt_alloc_violations = rt.rt_alloc_violations.load(MemoryOrder::Relaxed);
    m.cpu_load = detail::bits_to_f64(rt.cpu_load_bits.load(MemoryOrder::Relaxed));
    m.peak_cpu_load = detail::bits_to_f64(rt.peak_cpu_load_bits.load(MemoryOrder::Relaxed));
    m.stream_time_sec = (rt.sample_rate > 0) ? (as<f64>(m.frames_processed) / as<f64>(rt.sample_rate)) : 0.0;
    m.input_latency_frames = rt.input_latency_frames.load(MemoryOrder::Relaxed);
    m.output_latency_frames = rt.output_latency_frames.load(MemoryOrder::Relaxed);
    return m;
}

void AudioStream::reset_peak_cpu_load() noexcept {
    if (m_impl) {
        m_impl->rt.peak_cpu_load_bits.store(0, MemoryOrder::Relaxed);
    }
}

Error AudioStream::set_error_callback(StreamErrorCallback callback) {
    if (!m_impl) return Error(ErrorCode::InvalidArgument);
    LockGuard<Mutex> lock(m_impl->rt.error_cb_mutex);
    m_impl->rt.error_callback = move(callback);
    return Error::ok();
}

Error AudioStream::dummy_process_block(u32 frames,
                                       StreamStatus injected_status,
                                       ArrayRef<ArrayRef<f32>> injected_in,
                                       ArrayRef<MutArrayRef<f32>> captured_out) noexcept {
    if (!m_impl || !m_impl->ops || !m_impl->backend_stream) return Error(ErrorCode::InvalidArgument);
    if (!m_impl->ops->dummy_process_block) return Error(ErrorCode::NotSupported);

    const u32 eff_frames = (frames == 0) ? m_impl->rt.buffer_frames : frames;
    StaticArray<const f32*, kMaxChannels> in_ptrs{};
    const f32* const* raw_in = nullptr;
    if (!injected_in.empty()) {
        if (injected_in.size() < m_impl->rt.input_channels) return Error(ErrorCode::InvalidArgument);
        for (u32 c = 0; c < m_impl->rt.input_channels; ++c) {
            if (!injected_in[c].empty() && injected_in[c].size() < eff_frames) {
                return Error(ErrorCode::InvalidArgument);
            }
            in_ptrs[c] = injected_in[c].empty() ? nullptr : injected_in[c].data();
        }
        raw_in = in_ptrs.data();
    }

    StaticArray<f32*, kMaxChannels> out_ptrs{};
    f32* const* raw_out = nullptr;
    if (!captured_out.empty()) {
        if (captured_out.size() < m_impl->rt.output_channels) return Error(ErrorCode::InvalidArgument);
        for (u32 c = 0; c < m_impl->rt.output_channels; ++c) {
            if (!captured_out[c].empty() && captured_out[c].size() < eff_frames) {
                return Error(ErrorCode::InvalidArgument);
            }
            out_ptrs[c] = captured_out[c].empty() ? nullptr : captured_out[c].data();
        }
        raw_out = out_ptrs.data();
    }

    return m_impl->ops->dummy_process_block(m_impl->backend_stream, raw_in, raw_out, frames, injected_status);
}

// ============================================================================
// AudioContext
// ============================================================================

static const detail::BackendOps* resolve_backend_ops(Backend backend) noexcept {
    switch (backend) {
    case Backend::Wasapi:
#if defined(KEEL_AUDIODEVICE_HAS_WASAPI)
        return detail::get_wasapi_backend();
#else
        return nullptr;
#endif
    case Backend::Asio:
#if defined(KEEL_AUDIODEVICE_HAS_ASIO)
        return detail::get_asio_backend();
#else
        return nullptr;
#endif
    case Backend::Alsa:
#if defined(KEEL_AUDIODEVICE_HAS_ALSA)
        return detail::get_alsa_backend();
#else
        return nullptr;
#endif
    case Backend::Jack:
#if defined(KEEL_AUDIODEVICE_HAS_JACK)
        return detail::get_jack_backend();
#else
        return nullptr;
#endif
    case Backend::WebAudio:
#if defined(KEEL_AUDIODEVICE_HAS_WEBAUDIO)
        return detail::get_webaudio_backend();
#else
        return nullptr;
#endif
    case Backend::UsbAudio:
#if defined(KEEL_AUDIODEVICE_HAS_USBAUDIO)
        return detail::get_usbaudio_backend();
#else
        return nullptr;
#endif
    case Backend::Dummy:
        return detail::get_dummy_backend();
    case Backend::Auto:
    default:
        return nullptr;
    }
}

Array<Backend> AudioContext::available_backends(Allocator* alloc) {
    Array<Backend> list(alloc);
#if defined(KEEL_AUDIODEVICE_HAS_WASAPI)
    list.push_back(Backend::Wasapi);
#endif
#if defined(KEEL_AUDIODEVICE_HAS_ASIO)
    list.push_back(Backend::Asio);
#endif
#if defined(KEEL_AUDIODEVICE_HAS_JACK)
    list.push_back(Backend::Jack);
#endif
#if defined(KEEL_AUDIODEVICE_HAS_ALSA)
    list.push_back(Backend::Alsa);
#endif
#if defined(KEEL_AUDIODEVICE_HAS_WEBAUDIO)
    list.push_back(Backend::WebAudio);
#endif
#if defined(KEEL_AUDIODEVICE_HAS_USBAUDIO)
    list.push_back(Backend::UsbAudio);
#endif
    list.push_back(Backend::Dummy);
    return list;
}

AudioContext::~AudioContext() noexcept {
    if (!m_impl) return;
    if (m_impl->ops && m_impl->backend_ctx) {
        m_impl->ops->destroy_context(m_impl->backend_ctx, m_impl->alloc);
        m_impl->backend_ctx = nullptr;
    }
    Allocator* a = m_impl->alloc;
    m_impl->~Impl();
    a->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
    m_impl = nullptr;
}

AudioContext::AudioContext(AudioContext&& other) noexcept : m_impl(other.m_impl) { other.m_impl = nullptr; }

AudioContext& AudioContext::operator=(AudioContext&& other) noexcept {
    if (this != &other) {
        this->~AudioContext();
        m_impl = other.m_impl;
        other.m_impl = nullptr;
    }
    return *this;
}

Result<AudioContext> AudioContext::create(Backend backend, Allocator* alloc) {
    Allocator* a = alloc ? alloc : default_allocator();

    if (backend == Backend::Auto) {
        ArenaTemp scratch = get_scratch(a);
        Array<Backend> order = available_backends(scratch.allocator());
        for (usize i = 0; i < order.size(); ++i) {
            auto r = create(order[i], a);
            if (r.is_ok()) return r;
        }
        return Error(ErrorCode::NotSupported);
    }

    const detail::BackendOps* ops = resolve_backend_ops(backend);
    if (!ops) return Error(ErrorCode::NotSupported);

    auto ctx_res = ops->create_context(a);
    if (ctx_res.is_err()) return ctx_res.error();

    void* mem = a->try_alloc_bytes(sizeof(Impl), alignof(Impl));
    if (!mem) {
        ops->destroy_context(ctx_res.value(), a);
        return Error(ErrorCode::Overflow);
    }
    Impl* impl = new (mem) Impl{};
    impl->alloc = a;
    impl->ops = ops;
    impl->backend_ctx = ctx_res.value();
    return AudioContext(impl);
}

Backend AudioContext::backend() const noexcept { return m_impl ? m_impl->ops->id : Backend::Auto; }

Result<Array<DeviceInfo>> AudioContext::enumerate_devices(Allocator* alloc) const {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    return m_impl->ops->enumerate_devices(m_impl->backend_ctx, alloc ? alloc : m_impl->alloc);
}

Result<DeviceInfo> AudioContext::default_output_device(Allocator* alloc) const {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    Allocator* dst = alloc ? alloc : (m_impl->alloc ? m_impl->alloc : default_allocator());
    ArenaTemp scratch = get_scratch(dst);
    auto list_res = enumerate_devices(scratch.allocator());
    if (list_res.is_err()) return list_res.error();
    auto& list = list_res.value();
    for (usize i = 0; i < list.size(); ++i) {
        if (list[i].is_default_output && list[i].output_channels > 0) {
            return list[i].clone(dst);
        }
    }
    for (usize i = 0; i < list.size(); ++i) {
        if (list[i].output_channels > 0) {
            return list[i].clone(dst);
        }
    }
    return Error(ErrorCode::NotFound);
}

Result<DeviceInfo> AudioContext::default_input_device(Allocator* alloc) const {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    Allocator* dst = alloc ? alloc : (m_impl->alloc ? m_impl->alloc : default_allocator());
    ArenaTemp scratch = get_scratch(dst);
    auto list_res = enumerate_devices(scratch.allocator());
    if (list_res.is_err()) return list_res.error();
    auto& list = list_res.value();
    for (usize i = 0; i < list.size(); ++i) {
        if (list[i].is_default_input && list[i].input_channels > 0) {
            return list[i].clone(dst);
        }
    }
    for (usize i = 0; i < list.size(); ++i) {
        if (list[i].input_channels > 0) {
            return list[i].clone(dst);
        }
    }
    return Error(ErrorCode::NotFound);
}

Result<DeviceInfo> AudioContext::find_device(StringRef device_id, Allocator* alloc) const {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    Allocator* dst = alloc ? alloc : (m_impl->alloc ? m_impl->alloc : default_allocator());
    ArenaTemp scratch = get_scratch(dst);
    auto list_res = enumerate_devices(scratch.allocator());
    if (list_res.is_err()) return list_res.error();
    auto& list = list_res.value();
    for (usize i = 0; i < list.size(); ++i) {
        if (list[i].id.as_ref() == device_id) {
            return list[i].clone(dst);
        }
    }
    return Error(ErrorCode::NotFound);
}

Error AudioContext::set_device_change_callback(DeviceChangeCallback callback) {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    if (!m_impl->ops->set_device_change_callback) return Error(ErrorCode::NotSupported);
    return m_impl->ops->set_device_change_callback(m_impl->backend_ctx, move(callback));
}

Error AudioContext::show_control_panel(StringRef device_id) {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    if (!m_impl->ops->show_control_panel) return Error(ErrorCode::NotSupported);
    return m_impl->ops->show_control_panel(m_impl->backend_ctx, device_id);
}

Result<AudioStream> AudioContext::open_stream(const StreamConfig& config, ProcessCallback callback, Allocator* alloc) {
    if (!m_impl || !m_impl->ops) return Error(ErrorCode::InvalidArgument);
    if (config.output.channels == 0 && config.input.channels == 0) {
        return Error(ErrorCode::InvalidArgument);
    }
    if (config.output.channels > kMaxChannels || config.input.channels > kMaxChannels) {
        return Error(ErrorCode::OutOfRange);
    }
    if (config.sample_rate == 0 || config.buffer_frames == 0) {
        return Error(ErrorCode::InvalidArgument);
    }

    Allocator* a = alloc ? alloc : m_impl->alloc;
    void* mem = a->try_alloc_bytes(sizeof(AudioStream::Impl), alignof(AudioStream::Impl));
    if (!mem) return Error(ErrorCode::Overflow);

    AudioStream::Impl* impl = new (mem) AudioStream::Impl{};
    impl->alloc = a;
    impl->ops = m_impl->ops;

    auto& rt = impl->rt;
    rt.alloc = a;
    rt.backend = m_impl->ops->id;
    rt.sample_rate = config.sample_rate;
    rt.buffer_frames = config.buffer_frames;
    rt.input_channels = config.input.channels;
    rt.output_channels = config.output.channels;
    rt.input_first_channel = config.input.first_channel;
    rt.output_first_channel = config.output.first_channel;
    rt.format = config.format;
    rt.layout = config.layout;
    rt.share_mode = config.share_mode;
    rt.fixed_block_size = config.fixed_block_size;
    rt.minimize_latency = config.minimize_latency;
    rt.flush_denormals = config.flush_denormals;
    rt.detect_rt_allocations = config.detect_rt_allocations;
    rt.input_loopback = config.input.loopback;
    rt.dummy_realtime_thread = config.dummy_realtime_thread;
    rt.scratch_arena_bytes = config.scratch_arena_bytes;
    rt.callback = move(callback);
    rt.state.store(StreamState::Stopped, MemoryOrder::Relaxed);

    auto open_res = m_impl->ops->open_stream(m_impl->backend_ctx, &rt, config);
    if (open_res.is_err()) {
        impl->~Impl();
        a->free_bytes(impl, sizeof(AudioStream::Impl), alignof(AudioStream::Impl));
        return open_res.error();
    }

    impl->backend_stream = open_res.value();
    return AudioStream(impl);
}

} // namespace keel::audiodevice
