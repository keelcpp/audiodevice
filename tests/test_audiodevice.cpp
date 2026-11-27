#include "keel/audiodevice.h"

#include "keel/format.h"
#include "keel/math.h"
#include "keel/thread.h"
#include "keel/time.h"

namespace {

using namespace keel;
using namespace keel::audiodevice;

static u32 g_tests_run = 0;
static u32 g_tests_failed = 0;

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        ++g_tests_run;                                                                                 \
        if (!(cond)) {                                                                                 \
            ++g_tests_failed;                                                                          \
            keel::eprintln("FAIL [{}:{}]: {}", __FILE__, as<u32>(__LINE__), #cond);                    \
        }                                                                                              \
    } while (0)

static void test_sample_conversions() {
    constexpr u32 kCh = 4;
    constexpr u32 kFrames = 17;
    f32 src_data[kCh][kFrames]{};
    const f32* src_ptrs[kCh]{};
    f32 dst_data[kCh][kFrames]{};
    f32* dst_ptrs[kCh]{};

    for (u32 c = 0; c < kCh; ++c) {
        src_ptrs[c] = src_data[c];
        dst_ptrs[c] = dst_data[c];
        for (u32 f = 0; f < kFrames; ++f) {
            const f32 v = -0.95f + 1.9f * (as<f32>(c * kFrames + f) / as<f32>(kCh * kFrames - 1u));
            src_data[c][f] = v;
        }
    }

    // F32 planar -> I24 interleaved -> F32 planar (24-bit precision ~ 1.2e-7)
    u8 i24_buf[kCh * kFrames * 3]{};
    convert_from_f32_planar(src_ptrs, kCh, kFrames, i24_buf, SampleFormat::I24, ChannelLayout::Interleaved);
    convert_to_f32_planar(i24_buf, SampleFormat::I24, ChannelLayout::Interleaved, kCh, kFrames, dst_ptrs);
    for (u32 c = 0; c < kCh; ++c) {
        for (u32 f = 0; f < kFrames; ++f) {
            CHECK(keel::abs(src_data[c][f] - dst_data[c][f]) < 2.0e-7f);
        }
    }

    // F32 planar -> I16 planar -> I32 interleaved -> F64 planar -> F32 planar
    i16 i16_planes_raw[kCh][kFrames]{};
    void* i16_planes[kCh]{};
    for (u32 c = 0; c < kCh; ++c) i16_planes[c] = i16_planes_raw[c];
    convert_from_f32_planar(src_ptrs, kCh, kFrames, i16_planes, SampleFormat::I16, ChannelLayout::Planar);

    i32 i32_inter[kCh * kFrames]{};
    convert_samples(i16_planes, SampleFormat::I16, ChannelLayout::Planar, i32_inter, SampleFormat::I32,
                    ChannelLayout::Interleaved, kCh, kFrames);

    f64 f64_planes_raw[kCh][kFrames]{};
    void* f64_planes[kCh]{};
    for (u32 c = 0; c < kCh; ++c) f64_planes[c] = f64_planes_raw[c];
    convert_samples(i32_inter, SampleFormat::I32, ChannelLayout::Interleaved, f64_planes, SampleFormat::F64,
                    ChannelLayout::Planar, kCh, kFrames);

    convert_to_f32_planar(f64_planes, SampleFormat::F64, ChannelLayout::Planar, kCh, kFrames, dst_ptrs);
    for (u32 c = 0; c < kCh; ++c) {
        for (u32 f = 0; f < kFrames; ++f) {
            CHECK(keel::abs(src_data[c][f] - dst_data[c][f]) < 4.0e-5f);
        }
    }

    // Clipping + NaN safety for I16
    u32 nan_bits = 0x7FC00000u;
    f32 qnan = 0.0f;
    mem_copy(&qnan, &nan_bits, sizeof(qnan));
    f32 edge[4] = {-2.5f, 2.5f, 0.0f, qnan};
    const f32* edge_p[1] = {edge};
    i16 edge_out[4]{};
    convert_from_f32_planar(edge_p, 1, 4, edge_out, SampleFormat::I16, ChannelLayout::Interleaved);
    CHECK(edge_out[0] == -32768);
    CHECK(edge_out[1] == 32767);
    CHECK(edge_out[2] == 0);
    CHECK(edge_out[3] == 0);

    // Full 32-bit I32 <-> F64 lossless round-trip (verifies f64 intermediate never truncates to f32 24-bit mantissa)
    const i32 exact_i32[4] = {2147483647, -2147483647, 0x12345679, -0x12345679};
    f64 tmp_f64[4]{};
    i32 rt_i32[4]{};
    convert_samples(exact_i32, SampleFormat::I32, ChannelLayout::Interleaved, tmp_f64, SampleFormat::F64,
                    ChannelLayout::Interleaved, 1, 4);
    convert_samples(tmp_f64, SampleFormat::F64, ChannelLayout::Interleaved, rt_i32, SampleFormat::I32,
                    ChannelLayout::Interleaved, 1, 4);
    for (u32 i = 0; i < 4; ++i) {
        CHECK(rt_i32[i] == exact_i32[i]);
    }
}

static void test_ring_buffer_spsc() {
    constexpr u32 kCh = 8;
    auto rb_res = AudioRingBuffer::create(kCh, 512);
    CHECK(rb_res.is_ok());
    AudioRingBuffer rb = move(rb_res.value());
    CHECK(rb.channels() == kCh);
    CHECK(rb.capacity_frames() == 512);
    CHECK(rb.available_read() == 0);
    CHECK(rb.available_write() == 512);

    // Concurrent SPSC transfer of 64,000 frames across 8 channels
    constexpr u32 kTotalFrames = 64000;
    constexpr u32 kChunk = 97; // Prime chunk size to stress wrap-around
    Atomic<bool> mismatch{false};

    auto producer = Thread::spawn([&]() {
        f32 buf[kCh][kChunk]{};
        const f32* ptrs[kCh]{};
        for (u32 c = 0; c < kCh; ++c) ptrs[c] = buf[c];

        u32 sent = 0;
        while (sent < kTotalFrames) {
            const u32 n = min(kChunk, kTotalFrames - sent);
            for (u32 c = 0; c < kCh; ++c) {
                for (u32 i = 0; i < n; ++i) {
                    buf[c][i] = as<f32>((sent + i) * kCh + c);
                }
            }
            u32 off = 0;
            while (off < n) {
                const f32* sub[kCh]{};
                for (u32 c = 0; c < kCh; ++c) sub[c] = buf[c] + off;
                const u32 w = rb.write_planar(sub, n - off);
                if (w == 0) thread_yield();
                off += w;
            }
            sent += n;
        }
    });
    CHECK(producer.is_ok());

    f32 rx[kCh][131]{};
    f32* rx_ptrs[kCh]{};
    for (u32 c = 0; c < kCh; ++c) rx_ptrs[c] = rx[c];

    u32 received = 0;
    while (received < kTotalFrames) {
        const u32 want = min(131u, kTotalFrames - received);
        const u32 got = rb.read_planar(rx_ptrs, want);
        if (got == 0) {
            thread_yield();
            continue;
        }
        for (u32 c = 0; c < kCh; ++c) {
            for (u32 i = 0; i < got; ++i) {
                const f32 expected = as<f32>((received + i) * kCh + c);
                if (rx[c][i] != expected) {
                    mismatch.store(true, MemoryOrder::Relaxed);
                }
            }
        }
        received += got;
    }
    producer.value().join();

    CHECK(!mismatch.load(MemoryOrder::Acquire));
    CHECK(rb.available_read() == 0);
}

static void test_dummy_multichannel_and_alignment() {
    auto ctx_res = AudioContext::create(Backend::Dummy);
    CHECK(ctx_res.is_ok());
    AudioContext ctx = move(ctx_res.value());
    CHECK(ctx.backend() == Backend::Dummy);

    auto devs_res = ctx.enumerate_devices();
    CHECK(devs_res.is_ok());
    CHECK(devs_res.value().size() >= 3);

    auto madi = ctx.find_device("dummy:madi64");
    CHECK(madi.is_ok());
    CHECK(madi.value().input_channels == kMaxChannels);
    CHECK(madi.value().output_channels == kMaxChannels);
    CHECK(madi.value().input_channel_info.size() == kMaxChannels);

    // 32-channel full-duplex planar f32 with channel subset [16..47] + RT scratch arena
    StreamConfig cfg{};
    cfg.input.device_id = "dummy:madi64";
    cfg.input.channels = 32;
    cfg.input.first_channel = 16;
    cfg.output.device_id = "dummy:madi64";
    cfg.output.channels = 32;
    cfg.output.first_channel = 16;
    cfg.sample_rate = 96000;
    cfg.buffer_frames = 256;
    cfg.format = SampleFormat::F32;
    cfg.layout = ChannelLayout::Planar;
    cfg.fixed_block_size = true;
    cfg.flush_denormals = true;
    cfg.scratch_arena_bytes = 64u * 1024u;

    bool all_aligned = true;
    bool scratch_ok = true;
    bool denormal_flushed = true;
    auto stream_res = ctx.open_stream(cfg, [&](ProcessContext& pc) -> CallbackResult {
        if (pc.frame_count != 256 || pc.input_channels != 32 || pc.output_channels != 32) {
            return CallbackResult::Abort;
        }
        if (!pc.scratch) {
            scratch_ok = false;
        } else {
            MutArrayRef<f32> tmp = pc.scratch->alloc_slice<f32>(pc.frame_count);
            if (tmp.size() != pc.frame_count) scratch_ok = false;
        }
        // Check SIMD alignment of all 32 planes
        for (u32 c = 0; c < pc.output_channels; ++c) {
            auto in_ch = pc.in_channel<f32>(c);
            auto out_ch = pc.out_channel<f32>(c);
            if ((reinterpret_cast<usize>(in_ch.data()) % kSimdAlign) != 0 ||
                (reinterpret_cast<usize>(out_ch.data()) % kSimdAlign) != 0) {
                all_aligned = false;
            }
            const f32 gain = as<f32>(c + 1u);
            for (u32 i = 0; i < pc.frame_count; ++i) {
                out_ch[i] = in_ch[i] * gain;
            }
        }
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        volatile f32 tiny = 1.0e-40f;
        volatile f32 res = tiny + 0.0f;
        if (res != 0.0f) denormal_flushed = false;
#endif
        return CallbackResult::Continue;
    });
    CHECK(stream_res.is_ok());
    AudioStream stream = move(stream_res.value());
    CHECK(stream.start().is_ok());

    Array<f32> in_storage;
    Array<f32> out_storage;
    in_storage.resize(32u * 256u);
    out_storage.resize(32u * 256u);
    const f32* in_ptrs[32]{};
    f32* out_ptrs[32]{};
    for (u32 c = 0; c < 32; ++c) {
        f32* in_row = in_storage.data() + as<usize>(c) * 256u;
        f32* out_row = out_storage.data() + as<usize>(c) * 256u;
        in_ptrs[c] = in_row;
        out_ptrs[c] = out_row;
        for (u32 i = 0; i < 256; ++i) {
            in_row[i] = as<f32>(i) * 0.001f;
        }
    }

    CHECK(stream.dummy_process_block(in_ptrs, out_ptrs, 256, StreamStatus::InputOverflow).is_ok());
    CHECK(all_aligned);
    CHECK(scratch_ok);
    CHECK(denormal_flushed);

    for (u32 c = 0; c < 32; ++c) {
        const f32* in_row = in_storage.data() + as<usize>(c) * 256u;
        const f32* out_row = out_storage.data() + as<usize>(c) * 256u;
        for (u32 i = 0; i < 256; ++i) {
            const f32 expected = in_row[i] * as<f32>(c + 1u);
            CHECK(keel::abs(out_row[i] - expected) < 1e-5f);
        }
    }

    const StreamMetrics m = stream.metrics();
    CHECK(m.frames_processed == 256);
    CHECK(m.callback_count == 1);
    CHECK(m.input_overflows == 1);
    CHECK(m.output_underflows == 0);
    CHECK(stream.stop().is_ok());

    // Out-of-range channel request must fail cleanly
    cfg.output.first_channel = 48;
    cfg.output.channels = 32;
    auto bad_res = ctx.open_stream(cfg, [](ProcessContext&) { return CallbackResult::Continue; });
    CHECK(bad_res.is_err());
    CHECK(bad_res.error().code == ErrorCode::OutOfRange);
}

static void test_fixed_block_size_adapter() {
    auto ctx_res = AudioContext::create(Backend::Dummy);
    CHECK(ctx_res.is_ok());
    AudioContext ctx = move(ctx_res.value());

    // 1. Output-only: user wants strictly 256 frames, hardware ticks in co-prime 100-frame steps.
    {
        StreamConfig cfg{};
        cfg.output.device_id = "dummy:stereo";
        cfg.output.channels = 2;
        cfg.sample_rate = 48000;
        cfg.buffer_frames = 256;
        cfg.fixed_block_size = true;

        u32 sample_counter = 0;
        bool exact_block = true;
        auto s_res = ctx.open_stream(cfg, [&](ProcessContext& pc) -> CallbackResult {
            if (pc.frame_count != 256) exact_block = false;
            auto l = pc.out_channel<f32>(0);
            auto r = pc.out_channel<f32>(1);
            for (u32 i = 0; i < pc.frame_count; ++i) {
                l[i] = as<f32>(sample_counter);
                r[i] = -as<f32>(sample_counter);
                ++sample_counter;
            }
            return CallbackResult::Continue;
        });
        CHECK(s_res.is_ok());
        AudioStream stream = move(s_res.value());
        CHECK(stream.start().is_ok());

        f32 out_buf[2][100]{};
        f32* out_ptrs[2] = {out_buf[0], out_buf[1]};
        u32 verified = 0;
        for (u32 step = 0; step < 20; ++step) {
            CHECK(stream.dummy_process_block(nullptr, out_ptrs, 100).is_ok());
            for (u32 i = 0; i < 100; ++i) {
                CHECK(out_buf[0][i] == as<f32>(verified));
                CHECK(out_buf[1][i] == -as<f32>(verified));
                ++verified;
            }
        }
        CHECK(exact_block);
        CHECK(stream.stop().is_ok());
    }

    // 2. Full-duplex: user wants strictly 256 frames, hardware ticks in co-prime 100-frame steps (never underflows post-prime).
    {
        StreamConfig cfg{};
        cfg.input.device_id = "dummy:stereo";
        cfg.input.channels = 2;
        cfg.output.device_id = "dummy:stereo";
        cfg.output.channels = 2;
        cfg.sample_rate = 48000;
        cfg.buffer_frames = 256;
        cfg.fixed_block_size = true;

        bool exact_block = true;
        auto s_res = ctx.open_stream(cfg, [&](ProcessContext& pc) -> CallbackResult {
            if (pc.frame_count != 256) exact_block = false;
            for (u32 c = 0; c < 2; ++c) {
                auto in_ch = pc.in_channel<f32>(c);
                auto out_ch = pc.out_channel<f32>(c);
                for (u32 i = 0; i < pc.frame_count; ++i) {
                    out_ch[i] = in_ch[i] + 1000.0f;
                }
            }
            return CallbackResult::Continue;
        });
        CHECK(s_res.is_ok());
        AudioStream stream = move(s_res.value());
        CHECK(stream.start().is_ok());

        f32 in_buf[2][100]{};
        f32 out_buf[2][100]{};
        const f32* in_ptrs[2] = {in_buf[0], in_buf[1]};
        f32* out_ptrs[2] = {out_buf[0], out_buf[1]};

        u32 tx = 1;
        u32 rx_expected = 1;
        bool saw_signal = false;
        for (u32 step = 0; step < 30; ++step) {
            for (u32 i = 0; i < 100; ++i) {
                in_buf[0][i] = as<f32>(tx);
                in_buf[1][i] = as<f32>(tx);
                ++tx;
            }
            CHECK(stream.dummy_process_block(in_ptrs, out_ptrs, 100).is_ok());
            for (u32 i = 0; i < 100; ++i) {
                if (!saw_signal) {
                    if (out_buf[0][i] != 0.0f) saw_signal = true;
                }
                if (saw_signal) {
                    CHECK(out_buf[0][i] == as<f32>(rx_expected) + 1000.0f);
                    ++rx_expected;
                }
            }
        }
        CHECK(exact_block);
        CHECK(saw_signal);
        CHECK(rx_expected > 2000);
        CHECK(stream.metrics().output_underflows == 0);
        CHECK(stream.metrics().input_overflows == 0);
        CHECK(stream.stop().is_ok());
    }
}

static void test_dummy_realtime_thread_and_stop() {
    auto ctx_res = AudioContext::create(Backend::Dummy);
    CHECK(ctx_res.is_ok());
    AudioContext ctx = move(ctx_res.value());

    StreamConfig cfg{};
    cfg.output.device_id = "dummy:stereo";
    cfg.output.channels = 2;
    cfg.sample_rate = 48000;
    cfg.buffer_frames = 128;
    cfg.format = SampleFormat::I24;
    cfg.layout = ChannelLayout::Interleaved;
    cfg.dummy_realtime_thread = true;

    Atomic<u32> blocks{0};
    auto s_res = ctx.open_stream(cfg, [&](ProcessContext& /*pc*/) -> CallbackResult {
        const u32 n = blocks.fetch_add(1, MemoryOrder::Relaxed) + 1u;
        return (n >= 5u) ? CallbackResult::Stop : CallbackResult::Continue;
    });
    CHECK(s_res.is_ok());
    AudioStream stream = move(s_res.value());
    CHECK(stream.start().is_ok());

    const u64 deadline = monotonic_ms() + 1000ULL;
    while (stream.is_running() && monotonic_ms() < deadline) {
        sleep_ms(5);
    }
    CHECK(blocks.load(MemoryOrder::Acquire) == 5u);
    CHECK(stream.stop().is_ok());
}

static void test_stream_outlives_context() {
    AudioStream orphan;
    {
        auto ctx_res = AudioContext::create(Backend::Dummy);
        CHECK(ctx_res.is_ok());
        StreamConfig cfg{};
        cfg.output.device_id = "dummy:stereo";
        cfg.output.channels = 2;
        cfg.sample_rate = 48000;
        cfg.buffer_frames = 128;
        auto s_res = ctx_res.value().open_stream(cfg, [](ProcessContext& pc) -> CallbackResult {
            for (u32 c = 0; c < pc.output_channels; ++c) {
                auto ch = pc.out_channel<f32>(c);
                for (u32 i = 0; i < pc.frame_count; ++i) ch[i] = 0.25f;
            }
            return CallbackResult::Continue;
        });
        CHECK(s_res.is_ok());
        orphan = move(s_res.value());
    } // AudioContext destroyed here!

    CHECK(orphan.is_open());
    CHECK(orphan.start().is_ok());
    f32 out[2][128]{};
    f32* out_ptrs[2] = {out[0], out[1]};
    CHECK(orphan.dummy_process_block(nullptr, out_ptrs, 128).is_ok());
    CHECK(out[0][0] == 0.25f && out[1][127] == 0.25f);
    CHECK(orphan.stop().is_ok());
    orphan.close();
}

static void test_live_native_backends() {
    Array<Backend> backends = AudioContext::available_backends();
    CHECK(!backends.empty());

    keel::print("Available backends:");
    for (usize i = 0; i < backends.size(); ++i) {
        keel::print(" {}", backend_name(backends[i]));
    }
    keel::println("");

    for (usize bi = 0; bi < backends.size(); ++bi) {
        const Backend b = backends[bi];
        if (b == Backend::Dummy) continue;

        auto ctx_res = AudioContext::create(b);
        if (ctx_res.is_err()) {
            keel::println("  [{}] unavailable (err={})", backend_name(b), error_message(ctx_res.error()));
            continue;
        }
        AudioContext ctx = move(ctx_res.value());
        auto devs_res = ctx.enumerate_devices();
        CHECK(devs_res.is_ok());
        const auto& devs = devs_res.value();
        keel::println("  [{}] found {} device(s):", backend_name(b), devs.size());
        for (usize i = 0; i < devs.size(); ++i) {
            const auto& d = devs[i];
            keel::println("    - '{}' (in={}, out={}, sr={}Hz, buf={}..{}, pref={}, defIn={}, defOut={})",
                          d.name.as_ref(), d.input_channels, d.output_channels, d.preferred_sample_rate,
                          d.min_buffer_frames, d.max_buffer_frames, d.preferred_buffer_frames, d.is_default_input,
                          d.is_default_output);
        }

        // Brief silent playback smoke test on default output device if present.
        auto def_out = ctx.default_output_device();
        if (def_out.is_ok() && def_out.value().output_channels > 0) {
            const auto& d = def_out.value();
            StreamConfig cfg{};
            cfg.output.device_id = d.id.as_ref();
            cfg.output.channels = min(d.output_channels, 2u);
            cfg.sample_rate = (d.preferred_sample_rate > 0) ? d.preferred_sample_rate : 48000u;
            cfg.buffer_frames = (d.preferred_buffer_frames > 0) ? d.preferred_buffer_frames : 256u;
            cfg.format = SampleFormat::F32;
            cfg.layout = ChannelLayout::Planar;
            cfg.fixed_block_size = true;

            Atomic<u32> cb_hits{0};
            auto s_res = ctx.open_stream(cfg, [&](ProcessContext& pc) -> CallbackResult {
                cb_hits.fetch_add(1, MemoryOrder::Relaxed);
                for (u32 c = 0; c < pc.output_channels; ++c) {
                    auto ch = pc.out_channel<f32>(c);
                    mem_zero(ch.data(), ch.size() * sizeof(f32));
                }
                return CallbackResult::Continue;
            });
            if (s_res.is_ok()) {
                AudioStream stream = move(s_res.value());
                const Error start_err = stream.start();
                if (start_err.is_ok()) {
                    const u64 deadline = monotonic_ms() + 300ULL;
                    while (cb_hits.load(MemoryOrder::Acquire) < 3u && monotonic_ms() < deadline) {
                        sleep_ms(5);
                    }
                    const StreamMetrics m = stream.metrics();
                    keel::println("    [{}] smoke playback: callbacks={}, frames={}, lat_out={}, cpu={:.4f}",
                                  backend_name(b), m.callback_count, m.frames_processed, m.output_latency_frames,
                                  m.cpu_load);
                    CHECK(stream.stop().is_ok());
                    if (b == Backend::Wasapi || b == Backend::Asio) {
                        CHECK(m.callback_count > 0);
                        CHECK(m.frames_processed > 0);
                    }
                } else {
                    keel::println("    [{}] smoke start skipped (err={})", backend_name(b), error_message(start_err));
                }
            } else {
                keel::println("    [{}] smoke open skipped (err={})", backend_name(b), error_message(s_res.error()));
            }

            // Full-duplex F64 planar smoke test when device supports both input and output (e.g. ASIO)
            if (d.input_channels > 0 && d.output_channels > 0) {
                StreamConfig dcfg{};
                dcfg.input.device_id = d.id.as_ref();
                dcfg.input.channels = min(d.input_channels, 2u);
                dcfg.output.device_id = d.id.as_ref();
                dcfg.output.channels = min(d.output_channels, 2u);
                dcfg.sample_rate = (d.preferred_sample_rate > 0) ? d.preferred_sample_rate : 48000u;
                dcfg.buffer_frames = (d.preferred_buffer_frames > 0) ? d.preferred_buffer_frames : 256u;
                dcfg.format = SampleFormat::F64;
                dcfg.layout = ChannelLayout::Planar;
                dcfg.fixed_block_size = true;

                Atomic<u32> duplex_hits{0};
                auto ds_res = ctx.open_stream(dcfg, [&](ProcessContext& pc) -> CallbackResult {
                    const u32 n = duplex_hits.fetch_add(1, MemoryOrder::Relaxed) + 1u;
                    for (u32 c = 0; c < pc.output_channels; ++c) {
                        auto out_ch = pc.out_channel<f64>(c);
                        mem_zero(out_ch.data(), out_ch.size() * sizeof(f64));
                    }
                    return (n >= 4u) ? CallbackResult::Stop : CallbackResult::Continue;
                });
                if (ds_res.is_ok()) {
                    AudioStream ds = move(ds_res.value());
                    if (ds.start().is_ok()) {
                        const u64 dl = monotonic_ms() + 400ULL;
                        while (ds.is_running() && monotonic_ms() < dl) {
                            sleep_ms(5);
                        }
                        const StreamMetrics dm = ds.metrics();
                        keel::println("    [{}] smoke F64 full-duplex: callbacks={}, frames={}, lat_in={}, lat_out={}",
                                      backend_name(b), dm.callback_count, dm.frames_processed, dm.input_latency_frames,
                                      dm.output_latency_frames);
                        CHECK(ds.stop().is_ok());
                        CHECK(dm.callback_count >= 4u);
                        CHECK(dm.frames_processed > 0);
                    }
                }
            }

            // WASAPI separate-device full-duplex + loopback capture smoke tests
            if (b == Backend::Wasapi) {
                auto def_in = ctx.default_input_device();
                if (def_in.is_ok() && def_in.value().input_channels > 0) {
                    StreamConfig dcfg{};
                    dcfg.output.device_id = d.id.as_ref();
                    dcfg.output.channels = min(d.output_channels, 2u);
                    dcfg.input.device_id = def_in.value().id.as_ref();
                    dcfg.input.channels = min(def_in.value().input_channels, 2u);
                    dcfg.sample_rate = (d.preferred_sample_rate > 0) ? d.preferred_sample_rate : 48000u;
                    dcfg.buffer_frames = 256;
                    dcfg.format = SampleFormat::F32;
                    dcfg.layout = ChannelLayout::Planar;
                    dcfg.fixed_block_size = true;

                    Atomic<u32> dup_hits{0};
                    auto ds_res = ctx.open_stream(dcfg, [&](ProcessContext& pc) -> CallbackResult {
                        dup_hits.fetch_add(1, MemoryOrder::Relaxed);
                        for (u32 c = 0; c < pc.output_channels; ++c) {
                            auto out_ch = pc.out_channel<f32>(c);
                            mem_zero(out_ch.data(), out_ch.size() * sizeof(f32));
                        }
                        return CallbackResult::Continue;
                    });
                    if (ds_res.is_ok()) {
                        AudioStream ds = move(ds_res.value());
                        if (ds.start().is_ok()) {
                            const u64 dl = monotonic_ms() + 300ULL;
                            while (dup_hits.load(MemoryOrder::Acquire) < 4u && monotonic_ms() < dl) {
                                sleep_ms(5);
                            }
                            const StreamMetrics dm = ds.metrics();
                            keel::println("    [wasapi] smoke full-duplex: callbacks={}, frames={}, drifts={}",
                                          dm.callback_count, dm.frames_processed, dm.clock_drifts);
                            CHECK(ds.stop().is_ok());
                            CHECK(dm.callback_count > 0);
                        }
                    }
                }

                // Loopback capture smoke test (open & start/stop cleanly even when system audio is silent)
                StreamConfig lbcfg{};
                lbcfg.input.device_id = d.id.as_ref();
                lbcfg.input.channels = min(d.output_channels, 2u);
                lbcfg.input.loopback = true;
                lbcfg.sample_rate = (d.preferred_sample_rate > 0) ? d.preferred_sample_rate : 48000u;
                lbcfg.buffer_frames = 256;
                auto lb_res = ctx.open_stream(lbcfg, [](ProcessContext&) { return CallbackResult::Continue; });
                CHECK(lb_res.is_ok());
                if (lb_res.is_ok()) {
                    CHECK(lb_res.value().start().is_ok());
                    sleep_ms(20);
                    CHECK(lb_res.value().stop().is_ok());
                }
            }
        }
    }
}

} // namespace

int main() { // keel-lint: ignore
    test_sample_conversions();
    test_ring_buffer_spsc();
    test_dummy_multichannel_and_alignment();
    test_fixed_block_size_adapter();
    test_dummy_realtime_thread_and_stop();
    test_stream_outlives_context();
    test_live_native_backends();

    if (g_tests_failed == 0) {
        keel::println("ALL {} CHECKS PASSED!", g_tests_run);
        return 0;
    }
    keel::eprintln("{} / {} CHECKS FAILED!", g_tests_failed, g_tests_run);
    return 1;
}
