#if defined(KEEL_AUDIODEVICE_HAS_WEBAUDIO)

#include "audiodevice_internal.h"

#include "keel/format.h"

#include <emscripten/em_js.h>
#include <emscripten/webaudio.h>

namespace keel::audiodevice::detail {

namespace {

static constexpr u32 kWebAudioQuantumFrames = 128;
static Atomic<u64> g_webaudio_proc_counter{1};

EM_JS(int, keel_wa_is_supported, (), { // keel-lint: ignore
    return (typeof window !== 'undefined' && (typeof window.AudioContext !== 'undefined' || typeof window.webkitAudioContext !== 'undefined')) ? 1 : 0;
});

EM_JS(int, keel_wa_probe_max_channels, (), { // keel-lint: ignore
    try {
        var Ctx = window.AudioContext || window.webkitAudioContext;
        if (!Ctx) return 2;
        var ctx = new Ctx();
        var maxCh = (ctx.destination && ctx.destination.maxChannelCount) ? ctx.destination.maxChannelCount : 2;
        ctx.close();
        return maxCh;
    } catch (e) {
        return 2;
    }
});

EM_JS(int, keel_wa_probe_sample_rate, (), { // keel-lint: ignore
    try {
        var Ctx = window.AudioContext || window.webkitAudioContext;
        if (!Ctx) return 48000;
        var ctx = new Ctx();
        var sr = ctx.sampleRate || 48000;
        ctx.close();
        return sr | 0;
    } catch (e) {
        return 48000;
    }
});

EM_JS(void, keel_wa_configure_discrete_output, (int ctxHandle, int nodeHandle, int outChannels), { // keel-lint: ignore
    var ctx = emscriptenGetAudioObject(ctxHandle);
    var node = emscriptenGetAudioObject(nodeHandle);
    if (!ctx || !node) return;
    if (ctx.destination && outChannels > 0) {
        var maxCh = ctx.destination.maxChannelCount || 2;
        ctx.destination.channelCount = Math.min(outChannels, maxCh);
        ctx.destination.channelCountMode = 'explicit';
        ctx.destination.channelInterpretation = 'discrete';
        node.connect(ctx.destination);
    }
});

EM_JS(void, keel_wa_connect_mic_input, (int ctxHandle, int nodeHandle, int inChannels), { // keel-lint: ignore
    var ctx = emscriptenGetAudioObject(ctxHandle);
    var node = emscriptenGetAudioObject(nodeHandle);
    if (!ctx || !node || !navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) return;
    navigator.mediaDevices.getUserMedia({
        audio: {
            channelCount: { ideal: inChannels },
            echoCancellation: false,
            noiseSuppression: false,
            autoGainControl: false
        }
    }).then(function(mediaStream) {
        if (!node._keelAlive) {
            var tracks = mediaStream.getTracks();
            for (var i = 0; i < tracks.length; ++i) tracks[i].stop();
            return;
        }
        var src = ctx.createMediaStreamSource(mediaStream);
        src.channelCountMode = 'explicit';
        src.channelInterpretation = 'discrete';
        src.connect(node);
        node._keelMediaStream = mediaStream;
        node._keelInputSource = src;
    }).catch(function() {});
});

EM_JS(void, keel_wa_mark_node_alive, (int nodeHandle, int alive), { // keel-lint: ignore
    var node = emscriptenGetAudioObject(nodeHandle);
    if (node) node._keelAlive = (alive !== 0);
});

EM_JS(void, keel_wa_disconnect_input, (int nodeHandle), { // keel-lint: ignore
    var node = emscriptenGetAudioObject(nodeHandle);
    if (!node) return;
    node._keelAlive = false;
    if (node._keelInputSource) {
        try { node._keelInputSource.disconnect(); } catch (e) {}
        node._keelInputSource = null;
    }
    if (node._keelMediaStream) {
        var tracks = node._keelMediaStream.getTracks();
        for (var i = 0; i < tracks.length; ++i) tracks[i].stop();
        node._keelMediaStream = null;
    }
});

struct WebAudioContext {
    Allocator* alloc = nullptr;
};

struct WebAudioStream {
    Allocator* alloc = nullptr;
    StreamRuntime* rt = nullptr;
    EMSCRIPTEN_WEBAUDIO_T audio_ctx = 0;
    EMSCRIPTEN_AUDIO_WORKLET_NODE_T node = 0;
    FixedString<48> processor_name;
    u8* worklet_stack = nullptr;
    usize worklet_stack_bytes = 0;
    Atomic<u32> ref_count{1}; // +1 held while async AudioWorklet initialization chain is in flight
    Atomic<bool> worklet_ready{false};
    Atomic<bool> alive{true};
};

static void webaudio_release_stream(WebAudioStream* s) noexcept {
    if (!s) return;
    if (s->ref_count.fetch_sub(1, MemoryOrder::AcqRel) == 1u) {
        if (s->worklet_stack) {
            s->alloc->free_bytes(s->worklet_stack, s->worklet_stack_bytes, 16);
            s->worklet_stack = nullptr;
        }
        Allocator* a = s->alloc;
        s->~WebAudioStream();
        a->free_bytes(s, sizeof(WebAudioStream), alignof(WebAudioStream));
    }
}

static EM_BOOL webaudio_worklet_process(int num_inputs,              // keel-lint: ignore
                                        const AudioSampleFrame* inputs,
                                        int num_outputs,             // keel-lint: ignore
                                        AudioSampleFrame* outputs,
                                        int /*num_params*/,          // keel-lint: ignore
                                        const AudioParamFrame* /*params*/,
                                        void* user_data) {
    WebAudioStream* s = static_cast<WebAudioStream*>(user_data);
    if (!s || !s->alive.load(MemoryOrder::Acquire) || !s->rt) return EM_FALSE;

    const u32 frames = (num_outputs > 0 && outputs[0].samplesPerChannel > 0)
                           ? as<u32>(outputs[0].samplesPerChannel)
                           : kWebAudioQuantumFrames;

    if (s->rt->state.load(MemoryOrder::Acquire) != StreamState::Running) {
        if (num_outputs > 0 && outputs[0].data) {
            mem_zero(outputs[0].data, as<usize>(outputs[0].numberOfChannels) * as<usize>(frames) * sizeof(f32));
        }
        return EM_TRUE;
    }

    const f32* in_ptrs[kMaxChannels]{};
    f32* out_ptrs[kMaxChannels]{};

    if (s->rt->input_channels > 0 && num_inputs > 0 && inputs[0].data) {
        const u32 avail_in = as<u32>(inputs[0].numberOfChannels);
        for (u32 c = 0; c < s->rt->input_channels; ++c) {
            const u32 idx = s->rt->input_first_channel + c;
            in_ptrs[c] = (idx < avail_in) ? (inputs[0].data + as<usize>(idx) * as<usize>(frames)) : nullptr;
        }
    }

    if (s->rt->output_channels > 0 && num_outputs > 0 && outputs[0].data) {
        const u32 avail_out = as<u32>(outputs[0].numberOfChannels);
        for (u32 c = 0; c < s->rt->output_channels; ++c) {
            const u32 idx = s->rt->output_first_channel + c;
            out_ptrs[c] = (idx < avail_out) ? (outputs[0].data + as<usize>(idx) * as<usize>(frames)) : nullptr;
        }
    }

    const CallbackResult res = s->rt->process_hardware_f32_planar(
        s->rt->input_channels > 0 ? in_ptrs : nullptr,
        s->rt->output_channels > 0 ? out_ptrs : nullptr,
        frames,
        StreamStatus::None,
        monotonic_ns());

    if (res != CallbackResult::Continue) {
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    }
    return EM_TRUE;
}

static void webaudio_processor_created(EMSCRIPTEN_WEBAUDIO_T audio_ctx, EM_BOOL success, void* user_data) {
    WebAudioStream* s = static_cast<WebAudioStream*>(user_data);
    if (!s) return;
    if (!success || !s->alive.load(MemoryOrder::Acquire) || !s->rt) {
        webaudio_release_stream(s);
        return;
    }

    int out_ch_counts[1] = {static_cast<int>(max(s->rt->output_first_channel + s->rt->output_channels, 1u))}; // keel-lint: ignore
    EmscriptenAudioWorkletNodeCreateOptions opts{};
    opts.numberOfInputs = (s->rt->input_channels > 0) ? 1 : 0;
    opts.numberOfOutputs = (s->rt->output_channels > 0) ? 1 : 0;
    opts.outputChannelCounts = (s->rt->output_channels > 0) ? out_ch_counts : nullptr;

    s->node = emscripten_create_wasm_audio_worklet_node(audio_ctx, s->processor_name.c_str(), &opts,
                                                        &webaudio_worklet_process, s);
    keel_wa_mark_node_alive(static_cast<int>(s->node), 1); // keel-lint: ignore
    if (s->rt->output_channels > 0) {
        keel_wa_configure_discrete_output(static_cast<int>(audio_ctx), static_cast<int>(s->node), // keel-lint: ignore
                                          static_cast<int>(s->rt->output_first_channel + s->rt->output_channels)); // keel-lint: ignore
    }
    if (s->rt->input_channels > 0) {
        keel_wa_connect_mic_input(static_cast<int>(audio_ctx), static_cast<int>(s->node), // keel-lint: ignore
                                  static_cast<int>(s->rt->input_first_channel + s->rt->input_channels)); // keel-lint: ignore
    }
    s->worklet_ready.store(true, MemoryOrder::Release);
    webaudio_release_stream(s);
}

static void webaudio_thread_initialized(EMSCRIPTEN_WEBAUDIO_T audio_ctx, EM_BOOL success, void* user_data) {
    WebAudioStream* s = static_cast<WebAudioStream*>(user_data);
    if (!s) return;
    if (!success || !s->alive.load(MemoryOrder::Acquire)) {
        webaudio_release_stream(s);
        return;
    }

    WebAudioWorkletProcessorCreateOptions proc_opts{};
    proc_opts.name = s->processor_name.c_str();
    emscripten_create_wasm_audio_worklet_processor_async(audio_ctx, &proc_opts, &webaudio_processor_created, s);
}

static Result<void*> webaudio_create_context(Allocator* alloc) {
    if (keel_wa_is_supported() == 0) {
        return Error(ErrorCode::NotSupported);
    }
    void* mem = alloc->try_alloc_bytes(sizeof(WebAudioContext), alignof(WebAudioContext));
    if (!mem) return Error(ErrorCode::Overflow);
    WebAudioContext* ctx = new (mem) WebAudioContext{};
    ctx->alloc = alloc;
    return static_cast<void*>(ctx);
}

static void webaudio_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    WebAudioContext* ctx = static_cast<WebAudioContext*>(raw_ctx);
    ctx->~WebAudioContext();
    alloc->free_bytes(ctx, sizeof(WebAudioContext), alignof(WebAudioContext));
}

static Result<Array<DeviceInfo>> webaudio_enumerate_devices(void* /*raw_ctx*/, Allocator* alloc) {
    Array<DeviceInfo> out(alloc);
    DeviceInfo info;
    info.id = String::from("webaudio:default", alloc);
    info.name = String::from("Web Audio API (AudioWorklet)", alloc);
    info.backend = Backend::WebAudio;
    const u32 max_ch = clamp(as<u32>(keel_wa_probe_max_channels()), 2u, kMaxChannels);
    info.input_channels = max_ch;
    info.output_channels = max_ch;
    info.duplex_channels = max_ch;
    info.is_default_input = true;
    info.is_default_output = true;
    info.supports_exclusive = false;
    info.supports_loopback = false;
    info.preferred_sample_rate = as<u32>(keel_wa_probe_sample_rate());
    info.min_buffer_frames = kWebAudioQuantumFrames;
    info.max_buffer_frames = kWebAudioQuantumFrames;
    info.preferred_buffer_frames = kWebAudioQuantumFrames;
    info.native_formats_mask = sample_format_bit(SampleFormat::F32);
    info.sample_rates.push_back(info.preferred_sample_rate);
    out.push_back(move(info));
    return out;
}

static Result<void*> webaudio_open_stream(void* /*raw_ctx*/, StreamRuntime* rt, const StreamConfig& cfg) {
    if (cfg.input.loopback) return Error(ErrorCode::NotSupported);
    Allocator* alloc = rt->alloc;

    if (!cfg.fixed_block_size) {
        rt->buffer_frames = kWebAudioQuantumFrames;
    }
    if (!rt->prepare_buffers(kWebAudioQuantumFrames)) {
        return Error(ErrorCode::Overflow);
    }
    rt->input_latency_frames.store(cfg.input.channels > 0 ? kWebAudioQuantumFrames : 0u, MemoryOrder::Relaxed);
    rt->output_latency_frames.store(cfg.output.channels > 0 ? kWebAudioQuantumFrames : 0u, MemoryOrder::Relaxed);

    void* mem = alloc->try_alloc_bytes(sizeof(WebAudioStream), alignof(WebAudioStream));
    if (!mem) return Error(ErrorCode::Overflow);
    WebAudioStream* s = new (mem) WebAudioStream{};
    s->alloc = alloc;
    s->rt = rt;
    const u64 pid = g_webaudio_proc_counter.fetch_add(1, MemoryOrder::Relaxed);
    s->processor_name = format_fixed<48>("keel-dsp-{}", pid);

    s->worklet_stack_bytes = 64u * 1024u;
    s->worklet_stack = static_cast<u8*>(alloc->try_alloc_bytes(s->worklet_stack_bytes, 16));
    if (!s->worklet_stack) {
        s->~WebAudioStream();
        alloc->free_bytes(s, sizeof(WebAudioStream), alignof(WebAudioStream));
        return Error(ErrorCode::Overflow);
    }

    EmscriptenWebAudioCreateAttributes attrs{};
    attrs.latencyHint = cfg.minimize_latency ? "interactive" : "balanced";
    attrs.sampleRate = static_cast<uint32_t>(cfg.sample_rate); // keel-lint: ignore
    s->audio_ctx = emscripten_create_audio_context(&attrs);
    if (!s->audio_ctx) {
        alloc->free_bytes(s->worklet_stack, s->worklet_stack_bytes, 16);
        s->~WebAudioStream();
        alloc->free_bytes(s, sizeof(WebAudioStream), alignof(WebAudioStream));
        return Error(ErrorCode::IoError);
    }

    // Hold a ref for the in-flight async AudioWorklet initialization chain.
    s->ref_count.fetch_add(1, MemoryOrder::AcqRel);
    emscripten_start_wasm_audio_worklet_thread_async(s->audio_ctx, s->worklet_stack,
                                                     static_cast<int>(s->worklet_stack_bytes), // keel-lint: ignore
                                                     &webaudio_thread_initialized, s);
    return static_cast<void*>(s);
}

static Error webaudio_start_stream(void* raw_stream) {
    WebAudioStream* s = static_cast<WebAudioStream*>(raw_stream);
    s->rt->reset_rt_state();
    s->rt->state.store(StreamState::Running, MemoryOrder::Release);
    if (s->audio_ctx) {
        emscripten_resume_audio_context_sync(s->audio_ctx);
    }
    return Error::ok();
}

static Error webaudio_stop_stream(void* raw_stream) {
    WebAudioStream* s = static_cast<WebAudioStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static void webaudio_close_stream(void* raw_stream, Allocator* /*alloc*/) {
    if (!raw_stream) return;
    WebAudioStream* s = static_cast<WebAudioStream*>(raw_stream);
    s->alive.store(false, MemoryOrder::Release);
    s->rt->state.store(StreamState::Closed, MemoryOrder::Release);
    s->rt = nullptr;
    if (s->node) {
        keel_wa_disconnect_input(static_cast<int>(s->node)); // keel-lint: ignore
        s->node = 0;
    }
    if (s->audio_ctx) {
        emscripten_destroy_audio_context(s->audio_ctx);
        s->audio_ctx = 0;
    }
    webaudio_release_stream(s);
}

static constexpr BackendOps kWebAudioBackendOps = {
    Backend::WebAudio,
    &webaudio_create_context,
    &webaudio_destroy_context,
    &webaudio_enumerate_devices,
    nullptr,
    nullptr,
    &webaudio_open_stream,
    &webaudio_start_stream,
    &webaudio_stop_stream,
    &webaudio_stop_stream,
    &webaudio_close_stream,
    nullptr,
};

} // namespace

const BackendOps* get_webaudio_backend() noexcept { return &kWebAudioBackendOps; }

} // namespace keel::audiodevice::detail

#endif // KEEL_AUDIODEVICE_HAS_WEBAUDIO
