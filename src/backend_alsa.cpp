#if defined(KEEL_AUDIODEVICE_HAS_ALSA)

#include "audiodevice_internal.h"

#include "keel/dynlib.h"
#include "keel/format.h"
#include "keel/thread.h"

#include <errno.h> // keel-lint: ignore
#include <pthread.h>
#include <sched.h>
#include <stdlib.h> // keel-lint: ignore

namespace keel::audiodevice::detail {

namespace {

// Minimal ALSA ABI declarations loaded dynamically from `libasound.so.2` via `keel::DynLib`.
struct snd_pcm_t;
struct snd_pcm_hw_params_t;
struct snd_pcm_sw_params_t;

using snd_pcm_uframes_t = unsigned long; // keel-lint: ignore
using snd_pcm_sframes_t = long;          // keel-lint: ignore

static constexpr i32 kAlsaStreamPlayback = 0;
static constexpr i32 kAlsaStreamCapture = 1;
static constexpr i32 kAlsaAccessRwInterleaved = 3;
static constexpr i32 kAlsaAccessRwNonInterleaved = 4;

static constexpr i32 kAlsaFormatS16Le = 2;
static constexpr i32 kAlsaFormatS32Le = 10;
static constexpr i32 kAlsaFormatFloatLe = 14;
static constexpr i32 kAlsaFormatS24_3Le = 32;

struct AlsaApi {
    DynLib lib;

    int (*pcm_open)(snd_pcm_t**, const char*, int, int) = nullptr;                              // keel-lint: ignore
    int (*pcm_close)(snd_pcm_t*) = nullptr;                                                     // keel-lint: ignore
    int (*pcm_prepare)(snd_pcm_t*) = nullptr;                                                   // keel-lint: ignore
    int (*pcm_start)(snd_pcm_t*) = nullptr;                                                     // keel-lint: ignore
    int (*pcm_drop)(snd_pcm_t*) = nullptr;                                                      // keel-lint: ignore
    int (*pcm_drain)(snd_pcm_t*) = nullptr;                                                     // keel-lint: ignore
    int (*pcm_link)(snd_pcm_t*, snd_pcm_t*) = nullptr;                                          // keel-lint: ignore
    int (*pcm_recover)(snd_pcm_t*, int, int) = nullptr;                                         // keel-lint: ignore
    snd_pcm_sframes_t (*pcm_writei)(snd_pcm_t*, const void*, snd_pcm_uframes_t) = nullptr;
    snd_pcm_sframes_t (*pcm_readi)(snd_pcm_t*, void*, snd_pcm_uframes_t) = nullptr;
    snd_pcm_sframes_t (*pcm_writen)(snd_pcm_t*, void**, snd_pcm_uframes_t) = nullptr;
    snd_pcm_sframes_t (*pcm_readn)(snd_pcm_t*, void**, snd_pcm_uframes_t) = nullptr;

    usize (*hw_params_sizeof)() = nullptr;
    int (*hw_params_any)(snd_pcm_t*, snd_pcm_hw_params_t*) = nullptr;                           // keel-lint: ignore
    int (*hw_params_set_access)(snd_pcm_t*, snd_pcm_hw_params_t*, int) = nullptr;               // keel-lint: ignore
    int (*hw_params_set_format)(snd_pcm_t*, snd_pcm_hw_params_t*, int) = nullptr;               // keel-lint: ignore
    int (*hw_params_set_channels)(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned int) = nullptr;    // keel-lint: ignore
    int (*hw_params_set_rate_near)(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned int*, int*) = nullptr; // keel-lint: ignore
    int (*hw_params_set_period_size_near)(snd_pcm_t*, snd_pcm_hw_params_t*, snd_pcm_uframes_t*, int*) = nullptr; // keel-lint: ignore
    int (*hw_params_set_periods_near)(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned int*, int*) = nullptr; // keel-lint: ignore
    int (*hw_params)(snd_pcm_t*, snd_pcm_hw_params_t*) = nullptr;                               // keel-lint: ignore
    int (*hw_params_get_channels_max)(const snd_pcm_hw_params_t*, unsigned int*) = nullptr;     // keel-lint: ignore
    int (*hw_params_test_rate)(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned int, int) = nullptr;  // keel-lint: ignore
    int (*hw_params_test_format)(snd_pcm_t*, snd_pcm_hw_params_t*, int) = nullptr;              // keel-lint: ignore
    int (*hw_params_get_period_size_min)(const snd_pcm_hw_params_t*, snd_pcm_uframes_t*, int*) = nullptr; // keel-lint: ignore
    int (*hw_params_get_period_size_max)(const snd_pcm_hw_params_t*, snd_pcm_uframes_t*, int*) = nullptr; // keel-lint: ignore

    int (*device_name_hint)(int, const char*, void***) = nullptr;                               // keel-lint: ignore
    int (*device_name_free_hint)(void**) = nullptr;                                             // keel-lint: ignore
    char* (*device_name_get_hint)(const void*, const char*) = nullptr;
    using ErrorHandlerFn = void (*)(const char*, int, const char*, int, const char*, ...);      // keel-lint: ignore
    int (*lib_error_set_handler)(ErrorHandlerFn) = nullptr;                                     // keel-lint: ignore

    bool load() noexcept {
        auto r = DynLib::open("libasound.so.2");
        if (r.is_err()) r = DynLib::open("libasound.so");
        if (r.is_err()) return false;
        lib = move(r.value());

        pcm_open = lib.symbol<decltype(pcm_open)>("snd_pcm_open");
        pcm_close = lib.symbol<decltype(pcm_close)>("snd_pcm_close");
        pcm_prepare = lib.symbol<decltype(pcm_prepare)>("snd_pcm_prepare");
        pcm_start = lib.symbol<decltype(pcm_start)>("snd_pcm_start");
        pcm_drop = lib.symbol<decltype(pcm_drop)>("snd_pcm_drop");
        pcm_drain = lib.symbol<decltype(pcm_drain)>("snd_pcm_drain");
        pcm_link = lib.symbol<decltype(pcm_link)>("snd_pcm_link");
        pcm_recover = lib.symbol<decltype(pcm_recover)>("snd_pcm_recover");
        pcm_writei = lib.symbol<decltype(pcm_writei)>("snd_pcm_writei");
        pcm_readi = lib.symbol<decltype(pcm_readi)>("snd_pcm_readi");
        pcm_writen = lib.symbol<decltype(pcm_writen)>("snd_pcm_writen");
        pcm_readn = lib.symbol<decltype(pcm_readn)>("snd_pcm_readn");

        hw_params_sizeof = lib.symbol<decltype(hw_params_sizeof)>("snd_pcm_hw_params_sizeof");
        hw_params_any = lib.symbol<decltype(hw_params_any)>("snd_pcm_hw_params_any");
        hw_params_set_access = lib.symbol<decltype(hw_params_set_access)>("snd_pcm_hw_params_set_access");
        hw_params_set_format = lib.symbol<decltype(hw_params_set_format)>("snd_pcm_hw_params_set_format");
        hw_params_set_channels = lib.symbol<decltype(hw_params_set_channels)>("snd_pcm_hw_params_set_channels");
        hw_params_set_rate_near = lib.symbol<decltype(hw_params_set_rate_near)>("snd_pcm_hw_params_set_rate_near");
        hw_params_set_period_size_near =
            lib.symbol<decltype(hw_params_set_period_size_near)>("snd_pcm_hw_params_set_period_size_near");
        hw_params_set_periods_near =
            lib.symbol<decltype(hw_params_set_periods_near)>("snd_pcm_hw_params_set_periods_near");
        hw_params = lib.symbol<decltype(hw_params)>("snd_pcm_hw_params");
        hw_params_get_channels_max =
            lib.symbol<decltype(hw_params_get_channels_max)>("snd_pcm_hw_params_get_channels_max");
        hw_params_test_rate = lib.symbol<decltype(hw_params_test_rate)>("snd_pcm_hw_params_test_rate");
        hw_params_test_format = lib.symbol<decltype(hw_params_test_format)>("snd_pcm_hw_params_test_format");
        hw_params_get_period_size_min =
            lib.symbol<decltype(hw_params_get_period_size_min)>("snd_pcm_hw_params_get_period_size_min");
        hw_params_get_period_size_max =
            lib.symbol<decltype(hw_params_get_period_size_max)>("snd_pcm_hw_params_get_period_size_max");

        device_name_hint = lib.symbol<decltype(device_name_hint)>("snd_device_name_hint");
        device_name_free_hint = lib.symbol<decltype(device_name_free_hint)>("snd_device_name_free_hint");
        device_name_get_hint = lib.symbol<decltype(device_name_get_hint)>("snd_device_name_get_hint");
        lib_error_set_handler = lib.symbol<decltype(lib_error_set_handler)>("snd_lib_error_set_handler");

        return pcm_open && pcm_close && pcm_prepare && pcm_drop && pcm_writei && pcm_readi && hw_params_sizeof &&
               hw_params_any && hw_params_set_access && hw_params_set_format && hw_params_set_channels &&
               hw_params_set_rate_near && hw_params_set_period_size_near && hw_params_set_periods_near && hw_params;
    }
};

struct AlsaContext {
    Allocator* alloc = nullptr;
    AlsaApi api;
};

struct AlsaPcmEndpoint {
    snd_pcm_t* handle = nullptr;
    u32 hw_channels = 0;
    u32 first_channel = 0;
    u32 user_channels = 0;
    u32 period_frames = 0;
    SampleFormat hw_format = SampleFormat::F32;
    bool non_interleaved = false;
    u8* io_buf = nullptr;
    usize io_buf_bytes = 0;
    void* plane_ptrs[kMaxChannels]{};
};

struct AlsaStream {
    Allocator* alloc = nullptr;
    AlsaApi api; // Self-owned DynLib handle: AudioStream can safely outlive AudioContext
    StreamRuntime* rt = nullptr;
    AlsaPcmEndpoint out_ep;
    AlsaPcmEndpoint in_ep;
    PlanarF32Buffer in_planar;
    PlanarF32Buffer out_planar;
    bool linked = false;
    Atomic<bool> stop_flag{false};
    Thread worker;
};

static SampleFormat alsa_to_sample_format(i32 fmt) noexcept {
    switch (fmt) {
    case kAlsaFormatFloatLe:
        return SampleFormat::F32;
    case kAlsaFormatS32Le:
        return SampleFormat::I32;
    case kAlsaFormatS24_3Le:
        return SampleFormat::I24;
    case kAlsaFormatS16Le:
    default:
        return SampleFormat::I16;
    }
}

static void probe_alsa_direction(AlsaApi& api,
                                 const char* dev_name,
                                 i32 stream_dir,
                                 u32& out_channels,
                                 DeviceInfo& info,
                                 Allocator* alloc) {
    snd_pcm_t* pcm = nullptr;
    if (api.pcm_open(&pcm, dev_name, stream_dir, 1 /* SND_PCM_NONBLOCK */) < 0 || !pcm) return;

    const usize sz = api.hw_params_sizeof();
    void* mem = alloc->try_alloc_bytes(sz, 16);
    if (mem) {
        mem_zero(mem, sz);
        auto* params = static_cast<snd_pcm_hw_params_t*>(mem);
        if (api.hw_params_any(pcm, params) >= 0) {
            if (api.hw_params_get_channels_max) {
                unsigned int ch_max = 0; // keel-lint: ignore
                if (api.hw_params_get_channels_max(params, &ch_max) >= 0) {
                    out_channels = min(as<u32>(ch_max), kMaxChannels);
                }
            }
            if (api.hw_params_get_period_size_min && api.hw_params_get_period_size_max) {
                snd_pcm_uframes_t pmin = 0, pmax = 0;
                int dir = 0; // keel-lint: ignore
                if (api.hw_params_get_period_size_min(params, &pmin, &dir) >= 0 && info.min_buffer_frames == 0) {
                    info.min_buffer_frames = as<u32>(pmin);
                }
                if (api.hw_params_get_period_size_max(params, &pmax, &dir) >= 0 && info.max_buffer_frames == 0) {
                    info.max_buffer_frames = as<u32>(pmax);
                }
            }
            if (api.hw_params_test_rate && info.sample_rates.empty()) {
                static constexpr u32 kRates[] = {44100, 48000, 88200, 96000, 176400, 192000};
                for (u32 r : kRates) {
                    if (api.hw_params_test_rate(pcm, params, static_cast<unsigned int>(r), 0) == 0) { // keel-lint: ignore
                        info.sample_rates.push_back(r);
                    }
                }
            }
            if (api.hw_params_test_format) {
                if (api.hw_params_test_format(pcm, params, kAlsaFormatFloatLe) == 0)
                    info.native_formats_mask |= sample_format_bit(SampleFormat::F32);
                if (api.hw_params_test_format(pcm, params, kAlsaFormatS32Le) == 0)
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I32);
                if (api.hw_params_test_format(pcm, params, kAlsaFormatS24_3Le) == 0)
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I24);
                if (api.hw_params_test_format(pcm, params, kAlsaFormatS16Le) == 0)
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I16);
            }
        }
        alloc->free_bytes(mem, sz, 16);
    }
    api.pcm_close(pcm);
}

static Result<void*> alsa_create_context(Allocator* alloc) {
    void* mem = alloc->try_alloc_bytes(sizeof(AlsaContext), alignof(AlsaContext));
    if (!mem) return Error(ErrorCode::Overflow);
    AlsaContext* ctx = new (mem) AlsaContext{};
    ctx->alloc = alloc;
    if (!ctx->api.load()) {
        ctx->~AlsaContext();
        alloc->free_bytes(ctx, sizeof(AlsaContext), alignof(AlsaContext));
        return Error(ErrorCode::NotSupported);
    }
    return static_cast<void*>(ctx);
}

static void alsa_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    AlsaContext* ctx = static_cast<AlsaContext*>(raw_ctx);
    ctx->~AlsaContext();
    alloc->free_bytes(ctx, sizeof(AlsaContext), alignof(AlsaContext));
}

static void alsa_silent_error_handler(const char*, int, const char*, int, const char*, ...) noexcept {} // keel-lint: ignore

static Result<Array<DeviceInfo>> alsa_enumerate_devices(void* raw_ctx, Allocator* alloc) {
    AlsaContext* ctx = static_cast<AlsaContext*>(raw_ctx);
    Array<DeviceInfo> out(alloc);
    if (ctx->api.lib_error_set_handler) {
        keel::discard(ctx->api.lib_error_set_handler(&alsa_silent_error_handler));
    }

    if (ctx->api.device_name_hint && ctx->api.device_name_get_hint && ctx->api.device_name_free_hint) {
        void** hints = nullptr;
        if (ctx->api.device_name_hint(-1, "pcm", &hints) >= 0 && hints) {
            for (void** p = hints; *p != nullptr; ++p) {
                char* name = ctx->api.device_name_get_hint(*p, "NAME");
                char* desc = ctx->api.device_name_get_hint(*p, "DESC");
                char* ioid = ctx->api.device_name_get_hint(*p, "IOID");

                if (name && StringRef(name) != "null") {
                    DeviceInfo info;
                    info.id = String::from(StringRef(name), alloc);
                    info.name = desc ? String::from(StringRef(desc), alloc) : info.id.clone(alloc);
                    info.backend = Backend::Alsa;
                    info.supports_exclusive = true;
                    info.preferred_sample_rate = 48000;
                    info.preferred_buffer_frames = 256;

                    const bool can_out = !ioid || StringRef(ioid) == "Output";
                    const bool can_in = !ioid || StringRef(ioid) == "Input";
                    if (can_out) probe_alsa_direction(ctx->api, name, kAlsaStreamPlayback, info.output_channels, info, alloc);
                    if (can_in) probe_alsa_direction(ctx->api, name, kAlsaStreamCapture, info.input_channels, info, alloc);
                    info.duplex_channels = min(info.input_channels, info.output_channels);
                    info.is_default_output = (info.id.as_ref() == "default" && info.output_channels > 0);
                    info.is_default_input = (info.id.as_ref() == "default" && info.input_channels > 0);

                    if (info.output_channels > 0 || info.input_channels > 0) {
                        out.push_back(move(info));
                    }
                }

                if (name) free(name); // keel-lint: ignore
                if (desc) free(desc); // keel-lint: ignore
                if (ioid) free(ioid); // keel-lint: ignore
            }
            ctx->api.device_name_free_hint(hints);
        }
    }

    if (out.empty()) {
        DeviceInfo def;
        def.id = String::from("default", alloc);
        def.name = String::from("ALSA Default", alloc);
        def.backend = Backend::Alsa;
        def.is_default_input = true;
        def.is_default_output = true;
        def.supports_exclusive = true;
        def.preferred_sample_rate = 48000;
        def.preferred_buffer_frames = 256;
        probe_alsa_direction(ctx->api, "default", kAlsaStreamPlayback, def.output_channels, def, alloc);
        probe_alsa_direction(ctx->api, "default", kAlsaStreamCapture, def.input_channels, def, alloc);
        def.duplex_channels = min(def.input_channels, def.output_channels);
        if (def.output_channels > 0 || def.input_channels > 0) {
            out.push_back(move(def));
        }
    }

    return out;
}

static Error open_alsa_endpoint(AlsaApi& api,
                                i32 dir,
                                const ChannelSelection& sel,
                                u32 sample_rate,
                                u32 buffer_frames,
                                Allocator* alloc,
                                AlsaPcmEndpoint& ep) {
    ep.first_channel = sel.first_channel;
    ep.user_channels = sel.channels;
    String dev_id = sel.device_id.empty() ? String::from("default", alloc) : String::from(sel.device_id, alloc);

    if (api.pcm_open(&ep.handle, dev_id.c_str(), dir, 0) < 0 || !ep.handle) {
        return Error(ErrorCode::NotFound);
    }

    const usize sz = api.hw_params_sizeof();
    void* mem = alloc->try_alloc_bytes(sz, 16);
    if (!mem) {
        api.pcm_close(ep.handle);
        ep.handle = nullptr;
        return Error(ErrorCode::Overflow);
    }
    mem_zero(mem, sz);
    auto* params = static_cast<snd_pcm_hw_params_t*>(mem);

    Error err = Error::ok();
    if (api.hw_params_any(ep.handle, params) < 0) {
        err = Error(ErrorCode::IoError);
    }

    if (err.is_ok()) {
        if (api.pcm_writen && api.pcm_readn &&
            api.hw_params_set_access(ep.handle, params, kAlsaAccessRwNonInterleaved) >= 0) {
            ep.non_interleaved = true;
        } else if (api.hw_params_set_access(ep.handle, params, kAlsaAccessRwInterleaved) >= 0) {
            ep.non_interleaved = false;
        } else {
            err = Error(ErrorCode::NotSupported);
        }
    }

    if (err.is_ok()) {
        static constexpr i32 kFormats[] = {kAlsaFormatFloatLe, kAlsaFormatS32Le, kAlsaFormatS24_3Le, kAlsaFormatS16Le};
        bool fmt_ok = false;
        for (i32 f : kFormats) {
            if (api.hw_params_set_format(ep.handle, params, f) >= 0) {
                ep.hw_format = alsa_to_sample_format(f);
                fmt_ok = true;
                break;
            }
        }
        if (!fmt_ok) err = Error(ErrorCode::NotSupported);
    }

    if (err.is_ok()) {
        const u32 req_ch = sel.first_channel + sel.channels;
        if (api.hw_params_set_channels(ep.handle, params, static_cast<unsigned int>(req_ch)) < 0) { // keel-lint: ignore
            err = Error(ErrorCode::OutOfRange);
        } else {
            ep.hw_channels = req_ch;
        }
    }

    if (err.is_ok()) {
        unsigned int rate = static_cast<unsigned int>(sample_rate); // keel-lint: ignore
        int rdir = 0;                                               // keel-lint: ignore
        if (api.hw_params_set_rate_near(ep.handle, params, &rate, &rdir) < 0) {
            err = Error(ErrorCode::NotSupported);
        }
    }

    if (err.is_ok()) {
        snd_pcm_uframes_t period = static_cast<snd_pcm_uframes_t>(buffer_frames);
        int pdir = 0; // keel-lint: ignore
        if (api.hw_params_set_period_size_near(ep.handle, params, &period, &pdir) < 0 || period == 0) {
            err = Error(ErrorCode::IoError);
        } else {
            ep.period_frames = as<u32>(period);
        }
        unsigned int periods = 2; // keel-lint: ignore
        keel::discard(api.hw_params_set_periods_near(ep.handle, params, &periods, &pdir));
    }

    if (err.is_ok() && api.hw_params(ep.handle, params) < 0) {
        err = Error(ErrorCode::IoError);
    }

    alloc->free_bytes(mem, sz, 16);

    if (err.is_err()) {
        api.pcm_close(ep.handle);
        ep.handle = nullptr;
        return err;
    }

    const usize elem_bytes = sample_format_bytes(ep.hw_format);
    ep.io_buf_bytes = as<usize>(ep.hw_channels) * as<usize>(ep.period_frames) * elem_bytes;
    ep.io_buf = static_cast<u8*>(alloc->try_alloc_bytes(ep.io_buf_bytes, kSimdAlign));
    if (!ep.io_buf) {
        api.pcm_close(ep.handle);
        ep.handle = nullptr;
        return Error(ErrorCode::Overflow);
    }
    mem_zero(ep.io_buf, ep.io_buf_bytes);
    if (ep.non_interleaved) {
        const usize plane_bytes = as<usize>(ep.period_frames) * elem_bytes;
        for (u32 c = 0; c < ep.hw_channels; ++c) {
            ep.plane_ptrs[c] = ep.io_buf + as<usize>(c) * plane_bytes;
        }
    }

    return Error::ok();
}

static void close_alsa_endpoint(AlsaApi& api, AlsaPcmEndpoint& ep, Allocator* alloc) noexcept {
    if (ep.handle) {
        api.pcm_drop(ep.handle);
        api.pcm_close(ep.handle);
        ep.handle = nullptr;
    }
    if (ep.io_buf) {
        alloc->free_bytes(ep.io_buf, ep.io_buf_bytes, kSimdAlign);
        ep.io_buf = nullptr;
        ep.io_buf_bytes = 0;
    }
}

static Result<void*> alsa_open_stream(void* /*raw_ctx*/, StreamRuntime* rt, const StreamConfig& cfg) {
    if (cfg.input.loopback) return Error(ErrorCode::NotSupported);
    Allocator* alloc = rt->alloc;

    void* mem = alloc->try_alloc_bytes(sizeof(AlsaStream), alignof(AlsaStream));
    if (!mem) return Error(ErrorCode::Overflow);
    AlsaStream* s = new (mem) AlsaStream{};
    s->alloc = alloc;
    s->rt = rt;

    if (!s->api.load()) {
        s->~AlsaStream();
        alloc->free_bytes(s, sizeof(AlsaStream), alignof(AlsaStream));
        return Error(ErrorCode::NotSupported);
    }

    u32 max_hw = cfg.buffer_frames;
    if (cfg.output.channels > 0) {
        Error err = open_alsa_endpoint(s->api, kAlsaStreamPlayback, cfg.output, cfg.sample_rate, cfg.buffer_frames,
                                       alloc, s->out_ep);
        if (err.is_err()) {
            s->~AlsaStream();
            alloc->free_bytes(s, sizeof(AlsaStream), alignof(AlsaStream));
            return err;
        }
        max_hw = max(max_hw, s->out_ep.period_frames);
        rt->output_latency_frames.store(s->out_ep.period_frames * 2u, MemoryOrder::Relaxed);
    }
    if (cfg.input.channels > 0) {
        Error err = open_alsa_endpoint(s->api, kAlsaStreamCapture, cfg.input, cfg.sample_rate, cfg.buffer_frames,
                                       alloc, s->in_ep);
        if (err.is_err()) {
            close_alsa_endpoint(s->api, s->out_ep, alloc);
            s->~AlsaStream();
            alloc->free_bytes(s, sizeof(AlsaStream), alignof(AlsaStream));
            return err;
        }
        max_hw = max(max_hw, s->in_ep.period_frames);
        rt->input_latency_frames.store(s->in_ep.period_frames * 2u, MemoryOrder::Relaxed);
    }

    if (!cfg.fixed_block_size) {
        rt->buffer_frames = (s->out_ep.handle) ? s->out_ep.period_frames : s->in_ep.period_frames;
    }

    if (s->out_ep.handle && s->in_ep.handle && s->api.pcm_link) {
        s->linked = (s->api.pcm_link(s->in_ep.handle, s->out_ep.handle) >= 0);
    }

    if (!rt->prepare_buffers(max_hw) ||
        (cfg.input.channels > 0 && !s->in_planar.init(cfg.input.channels, max_hw, alloc)) ||
        (cfg.output.channels > 0 && !s->out_planar.init(cfg.output.channels, max_hw, alloc))) {
        close_alsa_endpoint(s->api, s->out_ep, alloc);
        close_alsa_endpoint(s->api, s->in_ep, alloc);
        s->~AlsaStream();
        alloc->free_bytes(s, sizeof(AlsaStream), alignof(AlsaStream));
        return Error(ErrorCode::Overflow);
    }

    return static_cast<void*>(s);
}

static void alsa_worker_loop(AlsaStream* s) noexcept {
    if (s->rt->minimize_latency) {
        sched_param sp{};
        sp.sched_priority = 50;
        keel::discard(pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp));
    }

    AlsaApi& api = s->api;
    const u32 frames = (s->out_ep.handle) ? s->out_ep.period_frames : s->in_ep.period_frames;

    // Pre-fill 2 silent periods on playback before entering duplex loop to prevent first-cycle `-EPIPE` on `hw:`.
    if (s->out_ep.handle) {
        mem_zero(s->out_ep.io_buf, s->out_ep.io_buf_bytes);
        for (u32 p = 0; p < 2u; ++p) {
            if (s->out_ep.non_interleaved) {
                keel::discard(api.pcm_writen(s->out_ep.handle, s->out_ep.plane_ptrs, s->out_ep.period_frames));
            } else {
                keel::discard(api.pcm_writei(s->out_ep.handle, s->out_ep.io_buf, s->out_ep.period_frames));
            }
        }
    }
    if (s->in_ep.handle && !s->linked && api.pcm_start) {
        keel::discard(api.pcm_start(s->in_ep.handle));
    }

    while (!s->stop_flag.load(MemoryOrder::Acquire)) {
        StreamStatus status = StreamStatus::None;
        const f32* const* in_ptrs = nullptr;

        if (s->in_ep.handle) {
            const snd_pcm_sframes_t got = s->in_ep.non_interleaved
                                              ? api.pcm_readn(s->in_ep.handle, s->in_ep.plane_ptrs, frames)
                                              : api.pcm_readi(s->in_ep.handle, s->in_ep.io_buf, frames);
            if (got < 0) {
                if (got == -EPIPE) status |= StreamStatus::InputOverflow;
                if (api.pcm_recover) keel::discard(api.pcm_recover(s->in_ep.handle, static_cast<int>(got), 1)); // keel-lint: ignore
                else keel::discard(api.pcm_prepare(s->in_ep.handle));
                s->in_planar.clear();
            } else {
                const u32 n = min(as<u32>(got), frames);
                if (s->in_ep.non_interleaved) {
                    const void* sub_planes[kMaxChannels]{};
                    for (u32 c = 0; c < s->in_ep.user_channels; ++c) {
                        sub_planes[c] = s->in_ep.plane_ptrs[s->in_ep.first_channel + c];
                    }
                    convert_to_f32_planar_raw(sub_planes, s->in_ep.hw_format, ChannelLayout::Planar, s->in_ep.user_channels,
                                              n, s->in_planar.planes);
                } else {
                    f32* all_planes[kMaxChannels]{};
                    for (u32 c = 0; c < s->in_ep.hw_channels; ++c) {
                        all_planes[c] = (c >= s->in_ep.first_channel && c < s->in_ep.first_channel + s->in_ep.user_channels)
                                            ? s->in_planar.planes[c - s->in_ep.first_channel]
                                            : nullptr;
                    }
                    convert_to_f32_planar_raw(s->in_ep.io_buf, s->in_ep.hw_format, ChannelLayout::Interleaved,
                                              s->in_ep.hw_channels, n, all_planes);
                }
            }
            in_ptrs = s->in_planar.planes;
        }

        f32* const* out_ptrs = s->out_ep.handle ? s->out_planar.planes : nullptr;
        const CallbackResult res =
            s->rt->process_hardware_f32_planar(in_ptrs, out_ptrs, frames, status, monotonic_ns());

        if (s->out_ep.handle) {
            if (s->out_ep.non_interleaved) {
                mem_zero(s->out_ep.io_buf, s->out_ep.io_buf_bytes);
                void* sub_planes[kMaxChannels]{};
                for (u32 c = 0; c < s->out_ep.user_channels; ++c) {
                    sub_planes[c] = s->out_ep.plane_ptrs[s->out_ep.first_channel + c];
                }
                convert_from_f32_planar_raw(s->out_planar.planes, s->out_ep.user_channels, frames, sub_planes,
                                            s->out_ep.hw_format, ChannelLayout::Planar);
            } else {
                const f32* all_planes[kMaxChannels]{};
                for (u32 c = 0; c < s->out_ep.hw_channels; ++c) {
                    all_planes[c] =
                        (c >= s->out_ep.first_channel && c < s->out_ep.first_channel + s->out_ep.user_channels)
                            ? s->out_planar.planes[c - s->out_ep.first_channel]
                            : nullptr;
                }
                convert_from_f32_planar_raw(all_planes, s->out_ep.hw_channels, frames, s->out_ep.io_buf,
                                            s->out_ep.hw_format, ChannelLayout::Interleaved);
            }

            const snd_pcm_sframes_t put = s->out_ep.non_interleaved
                                              ? api.pcm_writen(s->out_ep.handle, s->out_ep.plane_ptrs, frames)
                                              : api.pcm_writei(s->out_ep.handle, s->out_ep.io_buf, frames);
            if (put < 0) {
                if (put == -EPIPE) s->rt->output_underflows.fetch_add(1, MemoryOrder::Relaxed);
                if (api.pcm_recover) keel::discard(api.pcm_recover(s->out_ep.handle, static_cast<int>(put), 1)); // keel-lint: ignore
                else keel::discard(api.pcm_prepare(s->out_ep.handle));
            }
        }

        if (res != CallbackResult::Continue) {
            s->stop_flag.store(true, MemoryOrder::Release);
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            break;
        }
    }
}

static Error alsa_start_stream(void* raw_stream) {
    AlsaStream* s = static_cast<AlsaStream*>(raw_stream);
    s->rt->reset_rt_state();
    s->stop_flag.store(false, MemoryOrder::Release);
    if (s->out_ep.handle) keel::discard(s->api.pcm_prepare(s->out_ep.handle));
    if (s->in_ep.handle) keel::discard(s->api.pcm_prepare(s->in_ep.handle));
    s->rt->state.store(StreamState::Running, MemoryOrder::Release);

    auto th = Thread::spawn([s]() { alsa_worker_loop(s); }, "keel_alsa", s->alloc);
    if (th.is_err()) {
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
        return th.error();
    }
    s->worker = move(th.value());
    return Error::ok();
}

static Error alsa_stop_stream(void* raw_stream) {
    AlsaStream* s = static_cast<AlsaStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    s->stop_flag.store(true, MemoryOrder::Release);
    if (s->worker.joinable()) s->worker.join();
    if (s->out_ep.handle) {
        if (s->api.pcm_drain) keel::discard(s->api.pcm_drain(s->out_ep.handle));
        else keel::discard(s->api.pcm_drop(s->out_ep.handle));
    }
    if (s->in_ep.handle) keel::discard(s->api.pcm_drop(s->in_ep.handle));
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static Error alsa_abort_stream(void* raw_stream) {
    AlsaStream* s = static_cast<AlsaStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    s->stop_flag.store(true, MemoryOrder::Release);
    if (s->worker.joinable()) s->worker.join();
    if (s->out_ep.handle) keel::discard(s->api.pcm_drop(s->out_ep.handle));
    if (s->in_ep.handle) keel::discard(s->api.pcm_drop(s->in_ep.handle));
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static void alsa_close_stream(void* raw_stream, Allocator* alloc) {
    if (!raw_stream) return;
    AlsaStream* s = static_cast<AlsaStream*>(raw_stream);
    keel::discard(alsa_abort_stream(s));
    close_alsa_endpoint(s->api, s->out_ep, alloc);
    close_alsa_endpoint(s->api, s->in_ep, alloc);
    s->~AlsaStream();
    alloc->free_bytes(s, sizeof(AlsaStream), alignof(AlsaStream));
}

static constexpr BackendOps kAlsaBackendOps = {
    Backend::Alsa,
    &alsa_create_context,
    &alsa_destroy_context,
    &alsa_enumerate_devices,
    nullptr,
    nullptr,
    &alsa_open_stream,
    &alsa_start_stream,
    &alsa_stop_stream,
    &alsa_abort_stream,
    &alsa_close_stream,
    nullptr,
};

} // namespace

const BackendOps* get_alsa_backend() noexcept { return &kAlsaBackendOps; }

} // namespace keel::audiodevice::detail

#endif // KEEL_AUDIODEVICE_HAS_ALSA
