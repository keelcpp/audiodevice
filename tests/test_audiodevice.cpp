#include "keel/audiodevice.h"

#include "keel/format.h"
#include "keel/math.h"
#include "keel/memory_diag.h"
#include "keel/static_array.h"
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
    CHECK(sample_format_bytes(SampleFormat::U8) == 1u);
    CHECK(sample_format_name(SampleFormat::U8) == "u8");
    CHECK(backend_name(Backend::UsbAudio) == "usbaudio");

    constexpr u32 kCh = 4;
    constexpr u32 kFrames = 17;
    f32 src_data[kCh][kFrames]{};
    ArrayRef<f32> src_slices[kCh]{};
    f32 dst_data[kCh][kFrames]{};
    MutArrayRef<f32> dst_slices[kCh]{};

    for (u32 c = 0; c < kCh; ++c) {
        src_slices[c] = ArrayRef<f32>(src_data[c], kFrames);
        dst_slices[c] = MutArrayRef<f32>(dst_data[c], kFrames);
        for (u32 f = 0; f < kFrames; ++f) {
            const f32 v = -0.95f + 1.9f * (as<f32>(c * kFrames + f) / as<f32>(kCh * kFrames - 1u));
            src_data[c][f] = v;
        }
    }

    // F32 planar -> I24 interleaved -> F32 planar (24-bit precision ~ 1.2e-7)
    StaticArray<u8, kCh * kFrames * 3> i24_buf{};
    CHECK(convert_from_f32_planar_to_interleaved(src_slices, SampleFormat::I24, kCh, kFrames, i24_buf).is_ok());
    CHECK(convert_interleaved_to_f32_planar(i24_buf, SampleFormat::I24, kCh, kFrames, dst_slices).is_ok());
    for (u32 c = 0; c < kCh; ++c) {
        for (u32 f = 0; f < kFrames; ++f) {
            CHECK(keel::abs(src_data[c][f] - dst_data[c][f]) < 2.0e-7f);
        }
    }

    // F32 planar -> I16 planar -> I32 interleaved -> F64 planar -> F32 planar
    i16 i16_planes_raw[kCh][kFrames]{};
    MutByteRef i16_planes_mut[kCh]{};
    ByteRef i16_planes_const[kCh]{};
    for (u32 c = 0; c < kCh; ++c) {
        i16_planes_mut[c] = MutByteRef(reinterpret_cast<u8*>(i16_planes_raw[c]), kFrames * sizeof(i16));
        i16_planes_const[c] = ByteRef(reinterpret_cast<const u8*>(i16_planes_raw[c]), kFrames * sizeof(i16));
    }
    CHECK(convert_from_f32_planar_to_planar(src_slices, SampleFormat::I16, kCh, kFrames, i16_planes_mut).is_ok());

    i32 i32_inter[kCh * kFrames]{};
    MutByteRef i32_inter_mut(reinterpret_cast<u8*>(i32_inter), sizeof(i32_inter));
    ByteRef i32_inter_const(reinterpret_cast<const u8*>(i32_inter), sizeof(i32_inter));
    CHECK(convert_samples_planar_to_interleaved(i16_planes_const, SampleFormat::I16, SampleFormat::I32,
                                                kCh, kFrames, i32_inter_mut).is_ok());

    f64 f64_planes_raw[kCh][kFrames]{};
    MutByteRef f64_planes_mut[kCh]{};
    ByteRef f64_planes_const[kCh]{};
    for (u32 c = 0; c < kCh; ++c) {
        f64_planes_mut[c] = MutByteRef(reinterpret_cast<u8*>(f64_planes_raw[c]), kFrames * sizeof(f64));
        f64_planes_const[c] = ByteRef(reinterpret_cast<const u8*>(f64_planes_raw[c]), kFrames * sizeof(f64));
    }
    CHECK(convert_samples_interleaved_to_planar(i32_inter_const, SampleFormat::I32, SampleFormat::F64,
                                                kCh, kFrames, f64_planes_mut).is_ok());

    CHECK(convert_planar_to_f32_planar(f64_planes_const, SampleFormat::F64, kCh, kFrames, dst_slices).is_ok());
    for (u32 c = 0; c < kCh; ++c) {
        for (u32 f = 0; f < kFrames; ++f) {
            CHECK(keel::abs(src_data[c][f] - dst_data[c][f]) < 4.0e-5f);
        }
    }

    // U8 <-> I8 planar conversion
    u8 u8_plane[4] = {0u, 128u, 192u, 255u};
    i8 i8_plane[4]{};
    u8 u8_rt[4]{};
    const ByteRef u8_src[1] = {ByteRef(u8_plane, 4)};
    MutByteRef i8_dst[1] = {MutByteRef(reinterpret_cast<u8*>(i8_plane), 4)};
    const ByteRef i8_src[1] = {ByteRef(reinterpret_cast<const u8*>(i8_plane), 4)};
    MutByteRef u8_dst[1] = {MutByteRef(u8_rt, 4)};
    CHECK(convert_samples_planar(u8_src, SampleFormat::U8, SampleFormat::I8, 1, 4, i8_dst).is_ok());
    CHECK(convert_samples_planar(i8_src, SampleFormat::I8, SampleFormat::U8, 1, 4, u8_dst).is_ok());
    CHECK(u8_rt[0] == 0u && u8_rt[1] == 128u && u8_rt[2] == 192u && u8_rt[3] == 255u);

    // Clipping + NaN safety for I16
    u32 nan_bits = 0x7FC00000u;
    f32 qnan = 0.0f;
    mem_copy(&qnan, &nan_bits, sizeof(qnan));
    f32 edge[4] = {-2.5f, 2.5f, 0.0f, qnan};
    const ArrayRef<f32> edge_p[1] = {ArrayRef<f32>(edge, 4)};
    i16 edge_out[4]{};
    CHECK(convert_from_f32_planar_to_interleaved(
              edge_p, SampleFormat::I16, 1, 4,
              MutByteRef(reinterpret_cast<u8*>(edge_out), sizeof(edge_out))).is_ok());
    CHECK(edge_out[0] == -32768);
    CHECK(edge_out[1] == 32767);
    CHECK(edge_out[2] == 0);
    CHECK(edge_out[3] == 0);

    // Undersized output buffer rejected cleanly
    CHECK(!convert_from_f32_planar_to_interleaved(
               edge_p, SampleFormat::I16, 1, 4, MutByteRef(reinterpret_cast<u8*>(edge_out), 2u)).is_ok());

    // Full 32-bit I32 <-> F64 lossless round-trip
    const i32 exact_i32[4] = {2147483647, -2147483647, 0x12345679, -0x12345679};
    f64 tmp_f64[4]{};
    i32 rt_i32[4]{};
    CHECK(convert_samples_interleaved(ByteRef(reinterpret_cast<const u8*>(exact_i32), sizeof(exact_i32)),
                                      SampleFormat::I32, SampleFormat::F64, 1, 4,
                                      MutByteRef(reinterpret_cast<u8*>(tmp_f64), sizeof(tmp_f64))).is_ok());
    CHECK(convert_samples_interleaved(ByteRef(reinterpret_cast<const u8*>(tmp_f64), sizeof(tmp_f64)),
                                      SampleFormat::F64, SampleFormat::I32, 1, 4,
                                      MutByteRef(reinterpret_cast<u8*>(rt_i32), sizeof(rt_i32))).is_ok());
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

    // Quick interleaved write/read/discard check
    {
        StaticArray<f32, kCh * 4> inter_in{};
        StaticArray<f32, kCh * 4> inter_out{};
        for (usize i = 0; i < inter_in.size(); ++i) inter_in[i] = as<f32>(i + 1u);
        CHECK(rb.write_interleaved(inter_in, 4u) == 4u);
        CHECK(rb.discard(1u) == 1u);
        CHECK(rb.read_interleaved(3u, inter_out) == 3u);
        for (u32 f = 0; f < 3u; ++f) {
            for (u32 c = 0; c < kCh; ++c) {
                CHECK(inter_out[f * kCh + c] == inter_in[(f + 1u) * kCh + c]);
            }
        }
    }

    // Concurrent SPSC transfer of 64,000 frames across 8 channels
    constexpr u32 kTotalFrames = 64000;
    constexpr u32 kChunk = 97; // Prime chunk size to stress wrap-around
    Atomic<bool> mismatch{false};

    auto producer = Thread::spawn([&]() {
        f32 buf[kCh][kChunk]{};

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
                ArrayRef<f32> sub[kCh]{};
                for (u32 c = 0; c < kCh; ++c) sub[c] = ArrayRef<f32>(buf[c] + off, n - off);
                const u32 w = rb.write_planar(sub, n - off);
                if (w == 0) thread_yield();
                off += w;
            }
            sent += n;
        }
    });
    CHECK(producer.is_ok());

    f32 rx[kCh][131]{};
    MutArrayRef<f32> rx_slices[kCh]{};
    for (u32 c = 0; c < kCh; ++c) rx_slices[c] = MutArrayRef<f32>(rx[c], 131u);

    u32 received = 0;
    while (received < kTotalFrames) {
        const u32 want = min(131u, kTotalFrames - received);
        const u32 got = rb.read_planar(want, rx_slices);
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
    ArrayRef<f32> in_slices[32]{};
    MutArrayRef<f32> out_slices[32]{};
    for (u32 c = 0; c < 32; ++c) {
        f32* in_row = in_storage.data() + as<usize>(c) * 256u;
        f32* out_row = out_storage.data() + as<usize>(c) * 256u;
        for (u32 i = 0; i < 256; ++i) {
            in_row[i] = as<f32>(i) * 0.001f;
        }
        in_slices[c] = ArrayRef<f32>(in_row, 256u);
        out_slices[c] = MutArrayRef<f32>(out_row, 256u);
    }

    CHECK(stream.dummy_process_block(256, StreamStatus::InputOverflow, in_slices, out_slices).is_ok());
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
        MutArrayRef<f32> out_slices[2] = {MutArrayRef<f32>(out_buf[0], 100u), MutArrayRef<f32>(out_buf[1], 100u)};
        u32 verified = 0;
        for (u32 step = 0; step < 20; ++step) {
            CHECK(stream.dummy_process_block(100, {}, out_slices).is_ok());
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
        ArrayRef<f32> in_slices[2] = {ArrayRef<f32>(in_buf[0], 100u), ArrayRef<f32>(in_buf[1], 100u)};
        MutArrayRef<f32> out_slices[2] = {MutArrayRef<f32>(out_buf[0], 100u), MutArrayRef<f32>(out_buf[1], 100u)};

        u32 tx = 1;
        u32 rx_expected = 1;
        bool saw_signal = false;
        for (u32 step = 0; step < 30; ++step) {
            for (u32 i = 0; i < 100; ++i) {
                in_buf[0][i] = as<f32>(tx);
                in_buf[1][i] = as<f32>(tx);
                ++tx;
            }
            CHECK(stream.dummy_process_block(100, in_slices, out_slices).is_ok());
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
    MutArrayRef<f32> out_slices[2] = {MutArrayRef<f32>(out[0], 128u), MutArrayRef<f32>(out[1], 128u)};
    CHECK(orphan.dummy_process_block(128, {}, out_slices).is_ok());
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

static void test_rt_no_alloc_and_prewarmed_scratch() {
    auto ctx_res = AudioContext::create(Backend::Dummy);
    CHECK(ctx_res.is_ok());
    AudioContext ctx = move(ctx_res.value());

    // 1. Pre-warmed scratch arena inside RT callback triggers 0 NoAllocScope violations
    {
        StreamConfig cfg{};
        cfg.sample_rate = 48000;
        cfg.buffer_frames = 256;
        cfg.output.channels = 2;
        cfg.scratch_arena_bytes = 16384;

        auto s_res = ctx.open_stream(cfg, [](ProcessContext& pc) -> CallbackResult {
            if (!pc.scratch) return CallbackResult::Abort;
            MutArrayRef<f32> tmp = pc.scratch->alloc_slice<f32>(pc.frame_count);
            if (tmp.size() != pc.frame_count) return CallbackResult::Abort;
            tmp[0] = 0.5f;
            return CallbackResult::Continue;
        });
        CHECK(s_res.is_ok());
        AudioStream stream = move(s_res.value());
        CHECK(stream.start().is_ok());
        for (u32 b = 0; b < 3u; ++b) {
            CHECK(stream.dummy_process_block().is_ok());
        }
        CHECK(stream.metrics().rt_alloc_violations == 0ULL);
    }

    // 2. Accidental heap allocation on the RT callback is caught via NoAllocScope and recorded in StreamMetrics
    {
        struct CaptureCtx {
            u32 count = 0;
            MemoryViolationKind last_kind = MemoryViolationKind::MemoryLeak;
        };
        CaptureCtx cap{};
        const auto handler = [](const MemoryViolation& v, void* ud) noexcept -> bool {
            auto* c = static_cast<CaptureCtx*>(ud);
            ++c->count;
            c->last_kind = v.kind;
            return true;
        };
        set_memory_violation_handler(handler, &cap);

        StreamConfig cfg{};
        cfg.sample_rate = 48000;
        cfg.buffer_frames = 128;
        cfg.output.channels = 1;
        auto s_res = ctx.open_stream(cfg, [](ProcessContext&) -> CallbackResult {
            Array<f32> bad;
            bad.resize(16u, 0.0f);
            return CallbackResult::Continue;
        });
        CHECK(s_res.is_ok());
        AudioStream stream = move(s_res.value());
        CHECK(stream.start().is_ok());
        CHECK(stream.dummy_process_block().is_ok());
        CHECK(stream.metrics().rt_alloc_violations == 1ULL);
        CHECK(cap.count == 1u && cap.last_kind == MemoryViolationKind::NoAllocViolation);

        // 3. Opt-out via detect_rt_allocations = false records 0 violations
        cap.count = 0;
        cfg.detect_rt_allocations = false;
        auto opt_res = ctx.open_stream(cfg, [](ProcessContext&) -> CallbackResult {
            Array<f32> allowed_in_test;
            allowed_in_test.resize(16u, 0.0f);
            return CallbackResult::Continue;
        });
        CHECK(opt_res.is_ok());
        AudioStream opt_stream = move(opt_res.value());
        CHECK(opt_stream.start().is_ok());
        CHECK(opt_stream.dummy_process_block().is_ok());
        CHECK(opt_stream.metrics().rt_alloc_violations == 0ULL);
        CHECK(cap.count == 0u);

        set_memory_violation_handler(nullptr, nullptr);
    }
}

} // namespace

int main() {
    test_sample_conversions();
    test_ring_buffer_spsc();
    test_dummy_multichannel_and_alignment();
    test_fixed_block_size_adapter();
    test_dummy_realtime_thread_and_stop();
    test_stream_outlives_context();
    test_live_native_backends();
    test_rt_no_alloc_and_prewarmed_scratch();

    if (g_tests_failed == 0) {
        keel::println("ALL {} CHECKS PASSED!", g_tests_run);
        return 0;
    }
    keel::eprintln("{} / {} CHECKS FAILED!", g_tests_failed, g_tests_run);
    return 1;
}
