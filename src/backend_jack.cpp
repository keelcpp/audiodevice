#if defined(KEEL_AUDIODEVICE_HAS_JACK)

#include "audiodevice_internal.h"

#include "keel/dynlib.h"
#include "keel/format.h"

namespace keel::audiodevice::detail {

namespace {

// Minimal JACK C ABI declarations dynamically loaded from `libjack.so.0` (works natively with PipeWire-JACK too).
struct jack_client_t;
struct jack_port_t;

using jack_nframes_t = u32;
using jack_process_cb = int (*)(jack_nframes_t, void*); // keel-lint: ignore
using jack_xrun_cb = int (*)(void*);                    // keel-lint: ignore
using jack_shutdown_cb = void (*)(void*);

static constexpr u32 kJackNoStartServer = 0x01u;
static constexpr u64 kJackPortIsInput = 0x1ULL;
static constexpr u64 kJackPortIsOutput = 0x2ULL;
static constexpr u64 kJackPortIsPhysical = 0x4ULL;

struct JackApi {
    DynLib lib;

    jack_client_t* (*client_open)(const char*, int, int*, ...) = nullptr; // keel-lint: ignore
    int (*client_close)(jack_client_t*) = nullptr;                        // keel-lint: ignore
    int (*activate)(jack_client_t*) = nullptr;                            // keel-lint: ignore
    int (*deactivate)(jack_client_t*) = nullptr;                          // keel-lint: ignore
    jack_nframes_t (*get_sample_rate)(jack_client_t*) = nullptr;
    jack_nframes_t (*get_buffer_size)(jack_client_t*) = nullptr;
    const char** (*get_ports)(jack_client_t*, const char*, const char*, unsigned long) = nullptr; // keel-lint: ignore
    void (*jack_free)(void*) = nullptr;
    jack_port_t* (*port_register)(jack_client_t*, const char*, const char*, unsigned long, unsigned long) = nullptr; // keel-lint: ignore
    const char* (*port_name)(const jack_port_t*) = nullptr;
    void* (*port_get_buffer)(jack_port_t*, jack_nframes_t) = nullptr;
    int (*connect)(jack_client_t*, const char*, const char*) = nullptr; // keel-lint: ignore
    int (*set_process_callback)(jack_client_t*, jack_process_cb, void*) = nullptr; // keel-lint: ignore
    int (*set_xrun_callback)(jack_client_t*, jack_xrun_cb, void*) = nullptr;       // keel-lint: ignore
    void (*on_shutdown)(jack_client_t*, jack_shutdown_cb, void*) = nullptr;

    bool load() noexcept {
        auto r = DynLib::open("libjack.so.0");
        if (r.is_err()) r = DynLib::open("libjack.so");
        if (r.is_err()) return false;
        lib = move(r.value());

        client_open = lib.symbol<decltype(client_open)>("jack_client_open");
        client_close = lib.symbol<decltype(client_close)>("jack_client_close");
        activate = lib.symbol<decltype(activate)>("jack_activate");
        deactivate = lib.symbol<decltype(deactivate)>("jack_deactivate");
        get_sample_rate = lib.symbol<decltype(get_sample_rate)>("jack_get_sample_rate");
        get_buffer_size = lib.symbol<decltype(get_buffer_size)>("jack_get_buffer_size");
        get_ports = lib.symbol<decltype(get_ports)>("jack_get_ports");
        jack_free = lib.symbol<decltype(jack_free)>("jack_free");
        port_register = lib.symbol<decltype(port_register)>("jack_port_register");
        port_name = lib.symbol<decltype(port_name)>("jack_port_name");
        port_get_buffer = lib.symbol<decltype(port_get_buffer)>("jack_port_get_buffer");
        connect = lib.symbol<decltype(connect)>("jack_connect");
        set_process_callback = lib.symbol<decltype(set_process_callback)>("jack_set_process_callback");
        set_xrun_callback = lib.symbol<decltype(set_xrun_callback)>("jack_set_xrun_callback");
        on_shutdown = lib.symbol<decltype(on_shutdown)>("jack_on_shutdown");

        return client_open && client_close && activate && deactivate && get_sample_rate && get_buffer_size &&
               get_ports && jack_free && port_register && port_name && port_get_buffer && connect &&
               set_process_callback;
    }
};

struct JackContext {
    Allocator* alloc = nullptr;
    JackApi api;
};

struct JackStream {
    Allocator* alloc = nullptr;
    JackApi api; // Self-owned DynLib handle: AudioStream can safely outlive AudioContext
    StreamRuntime* rt = nullptr;
    jack_client_t* client = nullptr;
    jack_port_t* in_ports[kMaxChannels]{};
    jack_port_t* out_ports[kMaxChannels]{};
    u32 jack_frames = 0;
    bool active = false;
    Atomic<u32> pending_status{0};
};

static int jack_process_trampoline(jack_nframes_t nframes, void* arg) { // keel-lint: ignore
    JackStream* s = static_cast<JackStream*>(arg);
    if (!s || !s->rt) return 0;
    if (s->rt->state.load(MemoryOrder::Acquire) != StreamState::Running) {
        for (u32 c = 0; c < s->rt->output_channels; ++c) {
            f32* out = static_cast<f32*>(s->api.port_get_buffer(s->out_ports[c], nframes));
            if (out) mem_zero(out, as<usize>(nframes) * sizeof(f32));
        }
        return 0;
    }

    const f32* in_ptrs[kMaxChannels]{};
    f32* out_ptrs[kMaxChannels]{};
    for (u32 c = 0; c < s->rt->input_channels; ++c) {
        in_ptrs[c] = static_cast<const f32*>(s->api.port_get_buffer(s->in_ports[c], nframes));
    }
    for (u32 c = 0; c < s->rt->output_channels; ++c) {
        out_ptrs[c] = static_cast<f32*>(s->api.port_get_buffer(s->out_ports[c], nframes));
    }

    const StreamStatus status = from_underlying<StreamStatus>(s->pending_status.exchange(0, MemoryOrder::AcqRel));
    const CallbackResult res = s->rt->process_hardware_f32_planar(
        s->rt->input_channels > 0 ? in_ptrs : nullptr,
        s->rt->output_channels > 0 ? out_ptrs : nullptr,
        nframes,
        status,
        monotonic_ns());

    if (res != CallbackResult::Continue) {
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    }
    return 0;
}

static int jack_xrun_trampoline(void* arg) { // keel-lint: ignore
    JackStream* s = static_cast<JackStream*>(arg);
    if (s) {
        s->pending_status.fetch_or(to_underlying(StreamStatus::OutputUnderflow | StreamStatus::InputOverflow),
                                   MemoryOrder::AcqRel);
    }
    return 0;
}

static void jack_shutdown_trampoline(void* arg) {
    JackStream* s = static_cast<JackStream*>(arg);
    if (s && s->rt) {
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
        s->rt->notify_error(Error(ErrorCode::NotFound), StreamStatus::DeviceLost);
    }
}

static Result<void*> jack_create_context(Allocator* alloc) {
    void* mem = alloc->try_alloc_bytes(sizeof(JackContext), alignof(JackContext));
    if (!mem) return Error(ErrorCode::Overflow);
    JackContext* ctx = new (mem) JackContext{};
    ctx->alloc = alloc;
    if (!ctx->api.load()) {
        ctx->~JackContext();
        alloc->free_bytes(ctx, sizeof(JackContext), alignof(JackContext));
        return Error(ErrorCode::NotSupported);
    }
    // Probe whether a JACK / PipeWire-JACK server is actually reachable.
    int status = 0; // keel-lint: ignore
    jack_client_t* probe = ctx->api.client_open("keel_probe", static_cast<int>(kJackNoStartServer), &status); // keel-lint: ignore
    if (!probe) {
        ctx->~JackContext();
        alloc->free_bytes(ctx, sizeof(JackContext), alignof(JackContext));
        return Error(ErrorCode::NotFound);
    }
    ctx->api.client_close(probe);
    return static_cast<void*>(ctx);
}

static void jack_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    JackContext* ctx = static_cast<JackContext*>(raw_ctx);
    ctx->~JackContext();
    alloc->free_bytes(ctx, sizeof(JackContext), alignof(JackContext));
}

static Result<Array<DeviceInfo>> jack_enumerate_devices(void* raw_ctx, Allocator* alloc) {
    JackContext* ctx = static_cast<JackContext*>(raw_ctx);
    Array<DeviceInfo> out(alloc);

    int status = 0; // keel-lint: ignore
    jack_client_t* client = ctx->api.client_open("keel_enum", static_cast<int>(kJackNoStartServer), &status); // keel-lint: ignore
    if (!client) return out;

    DeviceInfo info;
    info.id = String::from("jack:system", alloc);
    info.name = String::from("JACK / PipeWire System Audio", alloc);
    info.backend = Backend::Jack;
    info.is_default_input = true;
    info.is_default_output = true;
    info.supports_exclusive = true;
    info.preferred_sample_rate = ctx->api.get_sample_rate(client);
    info.sample_rates.push_back(info.preferred_sample_rate);
    const u32 bsz = ctx->api.get_buffer_size(client);
    info.min_buffer_frames = bsz;
    info.max_buffer_frames = bsz;
    info.preferred_buffer_frames = bsz;
    info.native_formats_mask = sample_format_bit(SampleFormat::F32);

    const char** cap_ports =
        ctx->api.get_ports(client, nullptr, "32 bit float mono audio",
                           static_cast<unsigned long>(kJackPortIsPhysical | kJackPortIsOutput)); // keel-lint: ignore
    if (cap_ports) {
        for (u32 i = 0; cap_ports[i] != nullptr && i < kMaxChannels; ++i) {
            ChannelInfo ci;
            ci.index = i;
            ci.is_input = true;
            ci.name = String::from(StringRef(cap_ports[i]), alloc);
            info.input_channel_info.push_back(move(ci));
            ++info.input_channels;
        }
        ctx->api.jack_free(cap_ports);
    }

    const char** play_ports =
        ctx->api.get_ports(client, nullptr, "32 bit float mono audio",
                           static_cast<unsigned long>(kJackPortIsPhysical | kJackPortIsInput)); // keel-lint: ignore
    if (play_ports) {
        for (u32 i = 0; play_ports[i] != nullptr && i < kMaxChannels; ++i) {
            ChannelInfo ci;
            ci.index = i;
            ci.is_input = false;
            ci.name = String::from(StringRef(play_ports[i]), alloc);
            info.output_channel_info.push_back(move(ci));
            ++info.output_channels;
        }
        ctx->api.jack_free(play_ports);
    }

    info.duplex_channels = min(info.input_channels, info.output_channels);
    ctx->api.client_close(client);
    out.push_back(move(info));
    return out;
}

static Result<void*> jack_open_stream(void* /*raw_ctx*/, StreamRuntime* rt, const StreamConfig& cfg) {
    if (cfg.input.loopback) return Error(ErrorCode::NotSupported);
    Allocator* alloc = rt->alloc;

    void* mem = alloc->try_alloc_bytes(sizeof(JackStream), alignof(JackStream));
    if (!mem) return Error(ErrorCode::Overflow);
    JackStream* s = new (mem) JackStream{};
    s->alloc = alloc;
    s->rt = rt;

    if (!s->api.load()) {
        s->~JackStream();
        alloc->free_bytes(s, sizeof(JackStream), alignof(JackStream));
        return Error(ErrorCode::NotSupported);
    }

    String cname =
        cfg.stream_name.empty() ? String::from("keel_audiodevice", alloc) : String::from(cfg.stream_name, alloc);
    int status = 0; // keel-lint: ignore
    jack_client_t* client = s->api.client_open(cname.c_str(), static_cast<int>(kJackNoStartServer), &status); // keel-lint: ignore
    if (!client) {
        s->~JackStream();
        alloc->free_bytes(s, sizeof(JackStream), alignof(JackStream));
        return Error(ErrorCode::NotFound);
    }
    s->client = client;

    const u32 jack_sr = s->api.get_sample_rate(client);
    const u32 jack_bsz = s->api.get_buffer_size(client);
    rt->sample_rate = jack_sr;
    if (!cfg.fixed_block_size) {
        rt->buffer_frames = jack_bsz;
    }
    if (!rt->prepare_buffers(jack_bsz)) {
        s->api.client_close(client);
        s->~JackStream();
        alloc->free_bytes(s, sizeof(JackStream), alignof(JackStream));
        return Error(ErrorCode::Overflow);
    }
    rt->input_latency_frames.store(cfg.input.channels > 0 ? jack_bsz : 0u, MemoryOrder::Relaxed);
    rt->output_latency_frames.store(cfg.output.channels > 0 ? jack_bsz : 0u, MemoryOrder::Relaxed);
    s->jack_frames = jack_bsz;

    for (u32 c = 0; c < cfg.input.channels; ++c) {
        String pname = format_alloc(alloc, "in_{}", c + 1u);
        s->in_ports[c] = s->api.port_register(client, pname.c_str(), "32 bit float mono audio",
                                              static_cast<unsigned long>(kJackPortIsInput), 0); // keel-lint: ignore
        if (!s->in_ports[c]) {
            s->api.client_close(client);
            s->~JackStream();
            alloc->free_bytes(s, sizeof(JackStream), alignof(JackStream));
            return Error(ErrorCode::IoError);
        }
    }

    for (u32 c = 0; c < cfg.output.channels; ++c) {
        String pname = format_alloc(alloc, "out_{}", c + 1u);
        s->out_ports[c] = s->api.port_register(client, pname.c_str(), "32 bit float mono audio",
                                               static_cast<unsigned long>(kJackPortIsOutput), 0); // keel-lint: ignore
        if (!s->out_ports[c]) {
            s->api.client_close(client);
            s->~JackStream();
            alloc->free_bytes(s, sizeof(JackStream), alignof(JackStream));
            return Error(ErrorCode::IoError);
        }
    }

    s->api.set_process_callback(client, &jack_process_trampoline, s);
    if (s->api.set_xrun_callback) s->api.set_xrun_callback(client, &jack_xrun_trampoline, s);
    if (s->api.on_shutdown) s->api.on_shutdown(client, &jack_shutdown_trampoline, s);

    return static_cast<void*>(s);
}

static Error jack_start_stream(void* raw_stream) {
    JackStream* s = static_cast<JackStream*>(raw_stream);
    s->rt->reset_rt_state();
    s->pending_status.store(0, MemoryOrder::Relaxed);
    s->rt->state.store(StreamState::Running, MemoryOrder::Release);

    if (!s->active) {
        if (s->api.activate(s->client) != 0) {
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return Error(ErrorCode::IoError);
        }
        s->active = true;

        if (s->rt->input_channels > 0) {
            const char** cap_ports = s->api.get_ports(
                s->client, nullptr, "32 bit float mono audio",
                static_cast<unsigned long>(kJackPortIsPhysical | kJackPortIsOutput)); // keel-lint: ignore
            if (cap_ports) {
                u32 avail = 0;
                while (cap_ports[avail] != nullptr) ++avail;
                for (u32 c = 0; c < s->rt->input_channels; ++c) {
                    const u32 phys = s->rt->input_first_channel + c;
                    if (phys < avail) {
                        keel::discard(s->api.connect(s->client, cap_ports[phys], s->api.port_name(s->in_ports[c])));
                    }
                }
                s->api.jack_free(cap_ports);
            }
        }

        if (s->rt->output_channels > 0) {
            const char** play_ports = s->api.get_ports(
                s->client, nullptr, "32 bit float mono audio",
                static_cast<unsigned long>(kJackPortIsPhysical | kJackPortIsInput)); // keel-lint: ignore
            if (play_ports) {
                u32 avail = 0;
                while (play_ports[avail] != nullptr) ++avail;
                for (u32 c = 0; c < s->rt->output_channels; ++c) {
                    const u32 phys = s->rt->output_first_channel + c;
                    if (phys < avail) {
                        keel::discard(s->api.connect(s->client, s->api.port_name(s->out_ports[c]), play_ports[phys]));
                    }
                }
                s->api.jack_free(play_ports);
            }
        }
    }

    return Error::ok();
}

static Error jack_stop_stream(void* raw_stream) {
    JackStream* s = static_cast<JackStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    if (s->active) {
        keel::discard(s->api.deactivate(s->client));
        s->active = false;
    }
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static void jack_close_stream(void* raw_stream, Allocator* alloc) {
    if (!raw_stream) return;
    JackStream* s = static_cast<JackStream*>(raw_stream);
    keel::discard(jack_stop_stream(s));
    if (s->client) {
        s->api.client_close(s->client);
        s->client = nullptr;
    }
    s->~JackStream();
    alloc->free_bytes(s, sizeof(JackStream), alignof(JackStream));
}

static constexpr BackendOps kJackBackendOps = {
    Backend::Jack,
    &jack_create_context,
    &jack_destroy_context,
    &jack_enumerate_devices,
    nullptr,
    nullptr,
    &jack_open_stream,
    &jack_start_stream,
    &jack_stop_stream,
    &jack_stop_stream,
    &jack_close_stream,
    nullptr,
};

} // namespace

const BackendOps* get_jack_backend() noexcept { return &kJackBackendOps; }

} // namespace keel::audiodevice::detail

#endif // KEEL_AUDIODEVICE_HAS_JACK
