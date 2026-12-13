#include "audiodevice_internal.h"

#include "keel/format.h"
#include "keel/thread.h"

namespace keel::audiodevice::detail {

namespace {

struct DummyContext {
    Allocator* alloc = nullptr;
    Mutex cb_mutex;
    DeviceChangeCallback change_cb;
};

struct DummyStream {
    Allocator* alloc = nullptr;
    StreamRuntime* rt = nullptr;
    PlanarF32Buffer in_buf;
    PlanarF32Buffer out_buf;
    PlanarF32Buffer loopback_buf;
    u32 hw_frames = 256;
    bool use_thread = false;
    bool loopback = false;
    Atomic<bool> stop_flag{false};
    Thread worker;
};

static DeviceInfo make_dummy_device(StringRef id,
                                    StringRef name,
                                    u32 in_ch,
                                    u32 out_ch,
                                    bool def_in,
                                    bool def_out,
                                    Allocator* alloc) {
    DeviceInfo info;
    info.id = String::from(id, alloc);
    info.name = String::from(name, alloc);
    info.backend = Backend::Dummy;
    info.input_channels = in_ch;
    info.output_channels = out_ch;
    info.duplex_channels = min(in_ch, out_ch);
    info.is_default_input = def_in;
    info.is_default_output = def_out;
    info.supports_exclusive = true;
    info.supports_loopback = (out_ch > 0);
    info.preferred_sample_rate = 48000;
    info.min_buffer_frames = 16;
    info.max_buffer_frames = 8192;
    info.preferred_buffer_frames = 256;
    info.native_formats_mask = sample_format_bit(SampleFormat::U8) | sample_format_bit(SampleFormat::I8) |
                               sample_format_bit(SampleFormat::I16) | sample_format_bit(SampleFormat::I24) |
                               sample_format_bit(SampleFormat::I32) | sample_format_bit(SampleFormat::F32) |
                               sample_format_bit(SampleFormat::F64);

    static constexpr u32 kRates[] = {44100, 48000, 88200, 96000, 176400, 192000};
    for (u32 r : kRates) {
        info.sample_rates.push_back(r);
    }

    info.input_channel_info = Array<ChannelInfo>(alloc);
    info.input_channel_info.reserve(in_ch);
    for (u32 c = 0; c < in_ch; ++c) {
        ChannelInfo ci;
        ci.index = c;
        ci.group = c / 8u;
        ci.is_input = true;
        ci.name = format_alloc(alloc, "Dummy In {}", c + 1u);
        info.input_channel_info.push_back(move(ci));
    }

    info.output_channel_info = Array<ChannelInfo>(alloc);
    info.output_channel_info.reserve(out_ch);
    for (u32 c = 0; c < out_ch; ++c) {
        ChannelInfo ci;
        ci.index = c;
        ci.group = c / 8u;
        ci.is_input = false;
        ci.name = format_alloc(alloc, "Dummy Out {}", c + 1u);
        info.output_channel_info.push_back(move(ci));
    }

    return info;
}

static Result<void*> dummy_create_context(Allocator* alloc) {
    void* mem = alloc->try_alloc_bytes(sizeof(DummyContext), alignof(DummyContext));
    if (!mem) return Error(ErrorCode::Overflow);
    DummyContext* ctx = new (mem) DummyContext{};
    ctx->alloc = alloc;
    return static_cast<void*>(ctx);
}

static void dummy_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    DummyContext* ctx = static_cast<DummyContext*>(raw_ctx);
    ctx->~DummyContext();
    alloc->free_bytes(ctx, sizeof(DummyContext), alignof(DummyContext));
}

static Result<Array<DeviceInfo>> dummy_enumerate_devices(void* /*ctx*/, Allocator* alloc) {
    Array<DeviceInfo> out(alloc);
    out.push_back(make_dummy_device("dummy:stereo", "Keel Virtual Stereo (2 in / 2 out)", 2, 2, true, true, alloc));
    out.push_back(
        make_dummy_device("dummy:pro16", "Keel Virtual Studio 16x16", 16, 16, false, false, alloc));
    out.push_back(
        make_dummy_device("dummy:madi64", "Keel Virtual MADI 64x64", kMaxChannels, kMaxChannels, false, false, alloc));
    return out;
}

static Error dummy_set_device_change_callback(void* raw_ctx, DeviceChangeCallback cb) {
    DummyContext* ctx = static_cast<DummyContext*>(raw_ctx);
    LockGuard<Mutex> lock(ctx->cb_mutex);
    ctx->change_cb = move(cb);
    return Error::ok();
}

static u32 dummy_device_channels(StringRef id) noexcept {
    if (id == "dummy:madi64") return kMaxChannels;
    if (id == "dummy:pro16") return 16;
    if (id.empty() || id == "dummy:stereo") return 2;
    return 0;
}

static Result<void*> dummy_open_stream(void* /*raw_ctx*/, StreamRuntime* rt, const StreamConfig& cfg) {
    if (cfg.input.channels > 0) {
        const u32 max_in = dummy_device_channels(cfg.input.device_id);
        if (max_in == 0) return Error(ErrorCode::NotFound);
        if (cfg.input.first_channel + cfg.input.channels > max_in) return Error(ErrorCode::OutOfRange);
    }
    if (cfg.output.channels > 0) {
        const u32 max_out = dummy_device_channels(cfg.output.device_id);
        if (max_out == 0) return Error(ErrorCode::NotFound);
        if (cfg.output.first_channel + cfg.output.channels > max_out) return Error(ErrorCode::OutOfRange);
    }

    const u32 max_step = max(cfg.buffer_frames * 4u, 4096u);
    if (!rt->prepare_buffers(max_step)) {
        return Error(ErrorCode::Overflow);
    }
    rt->input_latency_frames.store(cfg.input.channels > 0 ? cfg.buffer_frames : 0u, MemoryOrder::Relaxed);
    rt->output_latency_frames.store(cfg.output.channels > 0 ? cfg.buffer_frames : 0u, MemoryOrder::Relaxed);

    Allocator* alloc = rt->alloc;
    void* mem = alloc->try_alloc_bytes(sizeof(DummyStream), alignof(DummyStream));
    if (!mem) return Error(ErrorCode::Overflow);

    DummyStream* s = new (mem) DummyStream{};
    s->alloc = alloc;
    s->rt = rt;
    s->hw_frames = cfg.buffer_frames;
    s->use_thread = cfg.dummy_realtime_thread;
    s->loopback = cfg.input.loopback;

    if (cfg.input.channels > 0 && !s->in_buf.init(cfg.input.channels, max_step, alloc)) {
        s->~DummyStream();
        alloc->free_bytes(s, sizeof(DummyStream), alignof(DummyStream));
        return Error(ErrorCode::Overflow);
    }
    if (cfg.output.channels > 0 && !s->out_buf.init(cfg.output.channels, max_step, alloc)) {
        s->~DummyStream();
        alloc->free_bytes(s, sizeof(DummyStream), alignof(DummyStream));
        return Error(ErrorCode::Overflow);
    }
    if (s->loopback && cfg.output.channels > 0 && !s->loopback_buf.init(cfg.output.channels, max_step, alloc)) {
        s->~DummyStream();
        alloc->free_bytes(s, sizeof(DummyStream), alignof(DummyStream));
        return Error(ErrorCode::Overflow);
    }

    return static_cast<void*>(s);
}

static Error dummy_start_stream(void* raw_stream) {
    DummyStream* s = static_cast<DummyStream*>(raw_stream);
    s->rt->reset_rt_state();
    s->loopback_buf.clear();
    s->stop_flag.store(false, MemoryOrder::Release);
    s->rt->state.store(StreamState::Running, MemoryOrder::Release);

    if (s->use_thread) {
        auto thread_res = Thread::spawn(
            [s]() {
                const u64 period_ns =
                    (as<u64>(s->hw_frames) * u64{1000000000}) / max(as<u64>(s->rt->sample_rate), u64{1});
                u64 next_ns = monotonic_ns();
                while (!s->stop_flag.load(MemoryOrder::Acquire)) {
                    const u64 now = monotonic_ns();
                    if (now < next_ns) {
                        sleep_ns(next_ns - now);
                    }
                    if (s->stop_flag.load(MemoryOrder::Acquire)) break;
                    next_ns += period_ns;

                    const f32* const* in_ptrs = nullptr;
                    if (s->rt->input_channels > 0) {
                        if (s->loopback && s->loopback_buf.channels >= s->rt->input_channels) {
                            in_ptrs = s->loopback_buf.planes;
                        } else {
                            s->in_buf.clear();
                            in_ptrs = s->in_buf.planes;
                        }
                    }
                    f32* const* out_ptrs = (s->rt->output_channels > 0) ? s->out_buf.planes : nullptr;
                    const CallbackResult res = s->rt->process_hardware_f32_planar(
                        in_ptrs, out_ptrs, s->hw_frames, StreamStatus::None, monotonic_ns());

                    if (s->loopback && out_ptrs && s->loopback_buf.channels == s->rt->output_channels) {
                        for (u32 c = 0; c < s->rt->output_channels; ++c) {
                            mem_copy(s->loopback_buf.planes[c], out_ptrs[c], as<usize>(s->hw_frames) * sizeof(f32));
                        }
                    }

                    if (res != CallbackResult::Continue) {
                        s->stop_flag.store(true, MemoryOrder::Release);
                        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
                        break;
                    }
                }
            },
            "keel_audio_dummy",
            s->alloc);
        if (thread_res.is_err()) {
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return thread_res.error();
        }
        s->worker = move(thread_res.value());
    }
    return Error::ok();
}

static Error dummy_stop_stream(void* raw_stream) {
    DummyStream* s = static_cast<DummyStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    s->stop_flag.store(true, MemoryOrder::Release);
    if (s->worker.joinable()) {
        s->worker.join();
    }
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static void dummy_close_stream(void* raw_stream, Allocator* alloc) {
    if (!raw_stream) return;
    DummyStream* s = static_cast<DummyStream*>(raw_stream);
    keel::discard(dummy_stop_stream(s));
    s->~DummyStream();
    alloc->free_bytes(s, sizeof(DummyStream), alignof(DummyStream));
}

static Error dummy_process_block_impl(void* raw_stream,
                                      const f32* const* injected_in,
                                      f32* const* captured_out,
                                      u32 frames,
                                      StreamStatus injected_status) {
    DummyStream* s = static_cast<DummyStream*>(raw_stream);
    if (s->rt->state.load(MemoryOrder::Acquire) != StreamState::Running) {
        return Error(ErrorCode::InvalidArgument);
    }
    const u32 n = (frames == 0) ? s->hw_frames : frames;
    if (n > s->rt->max_hw_frames) {
        return Error(ErrorCode::OutOfRange);
    }

    const f32* const* in_ptrs = nullptr;
    if (s->rt->input_channels > 0) {
        if (injected_in) {
            in_ptrs = injected_in;
        } else if (s->loopback && s->loopback_buf.channels >= s->rt->input_channels) {
            in_ptrs = s->loopback_buf.planes;
        } else {
            s->in_buf.clear();
            in_ptrs = s->in_buf.planes;
        }
    }

    f32* const* out_ptrs = nullptr;
    if (s->rt->output_channels > 0) {
        out_ptrs = captured_out ? captured_out : s->out_buf.planes;
    }

    const CallbackResult res =
        s->rt->process_hardware_f32_planar(in_ptrs, out_ptrs, n, injected_status, monotonic_ns());

    if (s->loopback && out_ptrs && s->loopback_buf.channels == s->rt->output_channels) {
        for (u32 c = 0; c < s->rt->output_channels; ++c) {
            mem_copy(s->loopback_buf.planes[c], out_ptrs[c], as<usize>(n) * sizeof(f32));
        }
    }

    if (res != CallbackResult::Continue) {
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    }
    return Error::ok();
}

static constexpr BackendOps kDummyBackendOps = {
    Backend::Dummy,
    &dummy_create_context,
    &dummy_destroy_context,
    &dummy_enumerate_devices,
    &dummy_set_device_change_callback,
    nullptr,
    &dummy_open_stream,
    &dummy_start_stream,
    &dummy_stop_stream,
    &dummy_stop_stream,
    &dummy_close_stream,
    &dummy_process_block_impl,
};

} // namespace

const BackendOps* get_dummy_backend() noexcept { return &kDummyBackendOps; }

} // namespace keel::audiodevice::detail
