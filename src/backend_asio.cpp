#if defined(KEEL_AUDIODEVICE_HAS_ASIO)

#include "audiodevice_internal.h"

#include "keel/bits.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <objbase.h>

#ifndef IEEE754_64FLOAT
#define IEEE754_64FLOAT 1
#endif
#ifndef NATIVE_INT64
#define NATIVE_INT64 0
#endif

#include <iasiodrv.h>

namespace keel::audiodevice::detail {

namespace {

struct AsioComScope {
    bool should_uninit = false;
    HRESULT hr = S_OK;

    AsioComScope() noexcept {
        hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            hr = S_OK;
            should_uninit = false;
        }
    }

    ~AsioComScope() noexcept {
        if (should_uninit) {
            CoUninitialize();
        }
    }
};

static String asio_wide_to_utf8(const wchar_t* wstr, Allocator* alloc) {
    if (!wstr || wstr[0] == L'\0') return String(alloc);
    const i32 needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr); // keel-lint: ignore
    if (needed <= 1) return String(alloc);
    String out(alloc);
    out.resize(as<usize>(needed - 1));
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr); // keel-lint: ignore
    return out;
}

static Array<wchar_t> asio_utf8_to_wide(StringRef s, Allocator* alloc) {
    Array<wchar_t> out(alloc);
    if (s.empty()) {
        out.push_back(L'\0');
        return out;
    }
    const i32 needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), as<i32>(s.size()), nullptr, 0); // keel-lint: ignore
    if (needed <= 0) {
        out.push_back(L'\0');
        return out;
    }
    out.resize(as<usize>(needed) + 1u);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), as<i32>(s.size()), out.data(), needed); // keel-lint: ignore
    out[as<usize>(needed)] = L'\0';
    return out;
}

struct RegisteredAsioDriver {
    String key_name;
    String description;
    String clsid_str;
    CLSID clsid{};
};

static Array<RegisteredAsioDriver> enumerate_asio_registry(Allocator* alloc) {
    Array<RegisteredAsioDriver> drivers(alloc);
    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &root) != ERROR_SUCCESS) {
        return drivers;
    }

    for (DWORD idx = 0;; ++idx) { // keel-lint: ignore
        wchar_t subkey[256]{};
        DWORD subkey_len = 256; // keel-lint: ignore
        const LSTATUS st = RegEnumKeyExW(root, idx, subkey, &subkey_len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) break;
        if (st != ERROR_SUCCESS) continue;

        HKEY drv_key = nullptr;
        if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &drv_key) != ERROR_SUCCESS) continue;

        wchar_t clsid_w[128]{};
        DWORD clsid_bytes = sizeof(clsid_w); // keel-lint: ignore
        DWORD type = 0;                      // keel-lint: ignore
        if (RegQueryValueExW(drv_key, L"CLSID", nullptr, &type, reinterpret_cast<LPBYTE>(clsid_w), &clsid_bytes) ==
                ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            CLSID clsid{};
            if (SUCCEEDED(CLSIDFromString(clsid_w, &clsid))) {
                RegisteredAsioDriver entry;
                entry.key_name = asio_wide_to_utf8(subkey, alloc);
                entry.clsid_str = asio_wide_to_utf8(clsid_w, alloc);
                entry.clsid = clsid;

                wchar_t desc_w[256]{};
                DWORD desc_bytes = sizeof(desc_w); // keel-lint: ignore
                if (RegQueryValueExW(drv_key, L"Description", nullptr, &type, reinterpret_cast<LPBYTE>(desc_w),
                                     &desc_bytes) == ERROR_SUCCESS &&
                    (type == REG_SZ || type == REG_EXPAND_SZ) && desc_w[0] != L'\0') {
                    entry.description = asio_wide_to_utf8(desc_w, alloc);
                } else {
                    entry.description = entry.key_name.clone(alloc);
                }
                drivers.push_back(move(entry));
            }
        }
        RegCloseKey(drv_key);
    }

    RegCloseKey(root);
    return drivers;
}

static usize asio_sample_type_bytes(ASIOSampleType t) noexcept {
    switch (t) {
    case ASIOSTInt16LSB:
    case ASIOSTInt16MSB:
        return 2;
    case ASIOSTInt24LSB:
    case ASIOSTInt24MSB:
        return 3;
    case ASIOSTInt32LSB:
    case ASIOSTInt32MSB:
    case ASIOSTFloat32LSB:
    case ASIOSTFloat32MSB:
    case ASIOSTInt32LSB16:
    case ASIOSTInt32LSB18:
    case ASIOSTInt32LSB20:
    case ASIOSTInt32LSB24:
    case ASIOSTInt32MSB16:
    case ASIOSTInt32MSB18:
    case ASIOSTInt32MSB20:
    case ASIOSTInt32MSB24:
        return 4;
    case ASIOSTFloat64LSB:
    case ASIOSTFloat64MSB:
        return 8;
    default:
        return 4;
    }
}

static u32 asio_sample_type_bit(ASIOSampleType t) noexcept {
    switch (t) {
    case ASIOSTInt16LSB:
    case ASIOSTInt16MSB:
        return sample_format_bit(SampleFormat::I16);
    case ASIOSTInt24LSB:
    case ASIOSTInt24MSB:
        return sample_format_bit(SampleFormat::I24);
    case ASIOSTInt32LSB:
    case ASIOSTInt32MSB:
    case ASIOSTInt32LSB16:
    case ASIOSTInt32LSB18:
    case ASIOSTInt32LSB20:
    case ASIOSTInt32LSB24:
    case ASIOSTInt32MSB16:
    case ASIOSTInt32MSB18:
    case ASIOSTInt32MSB20:
    case ASIOSTInt32MSB24:
        return sample_format_bit(SampleFormat::I32);
    case ASIOSTFloat32LSB:
    case ASIOSTFloat32MSB:
        return sample_format_bit(SampleFormat::F32);
    case ASIOSTFloat64LSB:
    case ASIOSTFloat64MSB:
        return sample_format_bit(SampleFormat::F64);
    default:
        return 0;
    }
}

static inline i32 sign_extend_n(u32 raw, u32 bits) noexcept {
    const u32 shift = 32u - bits;
    return static_cast<i32>(raw << shift) >> static_cast<i32>(shift);
}

template <typename DstT>
static void asio_channel_to_float(const void* src, ASIOSampleType type, u32 frames, DstT* dst) noexcept {
    if (!src || !dst || frames == 0) return;
    const u8* bytes = static_cast<const u8*>(src);

    switch (type) {
    case ASIOSTFloat32LSB: {
        if constexpr (IsSame<DstT, f32>) {
            mem_copy(dst, src, as<usize>(frames) * sizeof(f32));
        } else {
            const f32* p = static_cast<const f32*>(src);
            for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(p[i]);
        }
        return;
    }
    case ASIOSTFloat64LSB: {
        if constexpr (IsSame<DstT, f64>) {
            mem_copy(dst, src, as<usize>(frames) * sizeof(f64));
        } else {
            const f64* p = static_cast<const f64*>(src);
            for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(p[i]);
        }
        return;
    }
    case ASIOSTInt16LSB: {
        const i16* p = static_cast<const i16*>(src);
        for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(as<f64>(p[i]) * (1.0 / 32768.0));
        return;
    }
    case ASIOSTInt24LSB: {
        for (u32 i = 0; i < frames; ++i) {
            const u8* s = bytes + as<usize>(i) * 3u;
            const u32 u = as<u32>(s[0]) | (as<u32>(s[1]) << 8u) | (as<u32>(s[2]) << 16u);
            dst[i] = as<DstT>(as<f64>(sign_extend_n(u, 24u)) * (1.0 / 8388608.0));
        }
        return;
    }
    case ASIOSTInt32LSB: {
        const i32* p = static_cast<const i32*>(src);
        for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(as<f64>(p[i]) * (1.0 / 2147483648.0));
        return;
    }
    case ASIOSTInt32LSB16: {
        const u32* p = static_cast<const u32*>(src);
        for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(as<f64>(sign_extend_n(p[i], 16u)) * (1.0 / 32768.0));
        return;
    }
    case ASIOSTInt32LSB18: {
        const u32* p = static_cast<const u32*>(src);
        for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(as<f64>(sign_extend_n(p[i], 18u)) * (1.0 / 131072.0));
        return;
    }
    case ASIOSTInt32LSB20: {
        const u32* p = static_cast<const u32*>(src);
        for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(as<f64>(sign_extend_n(p[i], 20u)) * (1.0 / 524288.0));
        return;
    }
    case ASIOSTInt32LSB24: {
        const u32* p = static_cast<const u32*>(src);
        for (u32 i = 0; i < frames; ++i) dst[i] = as<DstT>(as<f64>(sign_extend_n(p[i], 24u)) * (1.0 / 8388608.0));
        return;
    }
    case ASIOSTInt16MSB: {
        for (u32 i = 0; i < frames; ++i) {
            u16 raw = 0;
            mem_copy(&raw, bytes + as<usize>(i) * 2u, 2);
            const i16 v = static_cast<i16>(byteswap(raw));
            dst[i] = as<DstT>(as<f64>(v) * (1.0 / 32768.0));
        }
        return;
    }
    case ASIOSTInt24MSB: {
        for (u32 i = 0; i < frames; ++i) {
            const u8* s = bytes + as<usize>(i) * 3u;
            const u32 u = (as<u32>(s[0]) << 16u) | (as<u32>(s[1]) << 8u) | as<u32>(s[2]);
            dst[i] = as<DstT>(as<f64>(sign_extend_n(u, 24u)) * (1.0 / 8388608.0));
        }
        return;
    }
    case ASIOSTInt32MSB: {
        for (u32 i = 0; i < frames; ++i) {
            u32 raw = 0;
            mem_copy(&raw, bytes + as<usize>(i) * 4u, 4);
            const i32 v = static_cast<i32>(byteswap(raw));
            dst[i] = as<DstT>(as<f64>(v) * (1.0 / 2147483648.0));
        }
        return;
    }
    case ASIOSTInt32MSB16:
    case ASIOSTInt32MSB18:
    case ASIOSTInt32MSB20:
    case ASIOSTInt32MSB24: {
        const u32 bits = (type == ASIOSTInt32MSB16)
                             ? 16u
                             : ((type == ASIOSTInt32MSB18) ? 18u : ((type == ASIOSTInt32MSB20) ? 20u : 24u));
        const f64 inv_scale = 1.0 / as<f64>(1u << (bits - 1u));
        for (u32 i = 0; i < frames; ++i) {
            u32 raw = 0;
            mem_copy(&raw, bytes + as<usize>(i) * 4u, 4);
            dst[i] = as<DstT>(as<f64>(sign_extend_n(byteswap(raw), bits)) * inv_scale);
        }
        return;
    }
    case ASIOSTFloat32MSB: {
        for (u32 i = 0; i < frames; ++i) {
            u32 raw = 0;
            mem_copy(&raw, bytes + as<usize>(i) * 4u, 4);
            raw = byteswap(raw);
            f32 v = 0.0f;
            mem_copy(&v, &raw, 4);
            dst[i] = as<DstT>(v);
        }
        return;
    }
    case ASIOSTFloat64MSB: {
        for (u32 i = 0; i < frames; ++i) {
            u64 raw = 0;
            mem_copy(&raw, bytes + as<usize>(i) * 8u, 8);
            raw = byteswap(raw);
            f64 v = 0.0;
            mem_copy(&v, &raw, 8);
            dst[i] = as<DstT>(v);
        }
        return;
    }
    default:
        mem_zero(dst, as<usize>(frames) * sizeof(DstT));
        return;
    }
}

template <typename SrcT>
static void float_to_asio_channel(const SrcT* src, u32 frames, void* dst, ASIOSampleType type) noexcept {
    if (!src || !dst || frames == 0) return;
    u8* bytes = static_cast<u8*>(dst);

    switch (type) {
    case ASIOSTFloat32LSB: {
        if constexpr (IsSame<SrcT, f32>) {
            mem_copy(dst, src, as<usize>(frames) * sizeof(f32));
        } else {
            f32* p = static_cast<f32*>(dst);
            for (u32 i = 0; i < frames; ++i) p[i] = as<f32>(src[i]);
        }
        return;
    }
    case ASIOSTFloat64LSB: {
        if constexpr (IsSame<SrcT, f64>) {
            mem_copy(dst, src, as<usize>(frames) * sizeof(f64));
        } else {
            f64* p = static_cast<f64*>(dst);
            for (u32 i = 0; i < frames; ++i) p[i] = as<f64>(src[i]);
        }
        return;
    }
    case ASIOSTInt16LSB: {
        i16* p = static_cast<i16*>(dst);
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 32768.0, -32768.0, 32767.0);
            p[i] = static_cast<i16>(round_i32(s));
        }
        return;
    }
    case ASIOSTInt24LSB: {
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 8388608.0, -8388608.0, 8388607.0);
            const u32 u = static_cast<u32>(round_i32(s));
            u8* d = bytes + as<usize>(i) * 3u;
            d[0] = static_cast<u8>(u & 0xFFu);
            d[1] = static_cast<u8>((u >> 8u) & 0xFFu);
            d[2] = static_cast<u8>((u >> 16u) & 0xFFu);
        }
        return;
    }
    case ASIOSTInt32LSB: {
        i32* p = static_cast<i32*>(dst);
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 2147483648.0, -2147483648.0, 2147483647.0);
            p[i] = static_cast<i32>(round_i64(s));
        }
        return;
    }
    case ASIOSTInt32LSB16: {
        i32* p = static_cast<i32*>(dst);
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 32768.0, -32768.0, 32767.0);
            p[i] = round_i32(s);
        }
        return;
    }
    case ASIOSTInt32LSB18: {
        i32* p = static_cast<i32*>(dst);
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 131072.0, -131072.0, 131071.0);
            p[i] = round_i32(s);
        }
        return;
    }
    case ASIOSTInt32LSB20: {
        i32* p = static_cast<i32*>(dst);
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 524288.0, -524288.0, 524287.0);
            p[i] = round_i32(s);
        }
        return;
    }
    case ASIOSTInt32LSB24: {
        i32* p = static_cast<i32*>(dst);
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 8388608.0, -8388608.0, 8388607.0);
            p[i] = round_i32(s);
        }
        return;
    }
    case ASIOSTInt16MSB: {
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 32768.0, -32768.0, 32767.0);
            const u16 v = byteswap(static_cast<u16>(static_cast<i16>(round_i32(s))));
            mem_copy(bytes + as<usize>(i) * 2u, &v, 2);
        }
        return;
    }
    case ASIOSTInt24MSB: {
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 8388608.0, -8388608.0, 8388607.0);
            const u32 u = static_cast<u32>(round_i32(s));
            u8* d = bytes + as<usize>(i) * 3u;
            d[0] = static_cast<u8>((u >> 16u) & 0xFFu);
            d[1] = static_cast<u8>((u >> 8u) & 0xFFu);
            d[2] = static_cast<u8>(u & 0xFFu);
        }
        return;
    }
    case ASIOSTInt32MSB: {
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * 2147483648.0, -2147483648.0, 2147483647.0);
            const u32 v = byteswap(static_cast<u32>(static_cast<i32>(round_i64(s))));
            mem_copy(bytes + as<usize>(i) * 4u, &v, 4);
        }
        return;
    }
    case ASIOSTInt32MSB16:
    case ASIOSTInt32MSB18:
    case ASIOSTInt32MSB20:
    case ASIOSTInt32MSB24: {
        const u32 bits = (type == ASIOSTInt32MSB16)
                             ? 16u
                             : ((type == ASIOSTInt32MSB18) ? 18u : ((type == ASIOSTInt32MSB20) ? 20u : 24u));
        const f64 scale = as<f64>(1u << (bits - 1u));
        const f64 lo = -scale;
        const f64 hi = scale - 1.0;
        for (u32 i = 0; i < frames; ++i) {
            const f64 s = is_nan(src[i]) ? 0.0 : clamp(as<f64>(src[i]) * scale, lo, hi);
            const u32 v = byteswap(static_cast<u32>(round_i32(s)));
            mem_copy(bytes + as<usize>(i) * 4u, &v, 4);
        }
        return;
    }
    case ASIOSTFloat32MSB: {
        for (u32 i = 0; i < frames; ++i) {
            const f32 fv = as<f32>(src[i]);
            u32 raw = 0;
            mem_copy(&raw, &fv, 4);
            raw = byteswap(raw);
            mem_copy(bytes + as<usize>(i) * 4u, &raw, 4);
        }
        return;
    }
    case ASIOSTFloat64MSB: {
        for (u32 i = 0; i < frames; ++i) {
            const f64 dv = as<f64>(src[i]);
            u64 raw = 0;
            mem_copy(&raw, &dv, 8);
            raw = byteswap(raw);
            mem_copy(bytes + as<usize>(i) * 8u, &raw, 8);
        }
        return;
    }
    default:
        return;
    }
}

struct AsioContext {
    Allocator* alloc = nullptr;
    AsioComScope com;
};

struct AsioStream {
    AsioComScope com; // Keeps COM initialized even if AudioContext is destroyed before AudioStream
    Allocator* alloc = nullptr;
    StreamRuntime* rt = nullptr;
    IASIO* driver = nullptr;
    u32 asio_buffer_frames = 0;
    u32 total_asio_channels = 0;
    bool buffers_created = false;
    bool use_output_ready = false;

    ASIOBufferInfo buffer_infos[kMaxChannels * 2]{};
    ASIOSampleType in_types[kMaxChannels]{};
    ASIOSampleType out_types[kMaxChannels]{};
    PlanarF32Buffer in_planar;
    PlanarF32Buffer out_planar;
    PlanarF64Buffer in_planar_f64;
    PlanarF64Buffer out_planar_f64;
    Atomic<u32> pending_status{0};
    Atomic<bool> callback_stop_requested{false};
};

// ASIO callbacks carry no user_data pointer, so at most one ASIO stream may be active process-wide.
static Mutex g_asio_lifecycle_mutex;
static Atomic<AsioStream*> g_active_asio_stream{nullptr};

static void asio_zero_output_buffers(AsioStream* s, u32 buf_idx) noexcept {
    const u32 in_ch = s->rt->input_channels;
    const u32 out_ch = s->rt->output_channels;
    const u32 frames = s->asio_buffer_frames;
    for (u32 c = 0; c < out_ch; ++c) {
        void* raw = s->buffer_infos[in_ch + c].buffers[buf_idx];
        if (raw) {
            mem_zero(raw, as<usize>(frames) * asio_sample_type_bytes(s->out_types[c]));
        }
    }
    if (s->use_output_ready && s->driver) {
        s->driver->outputReady();
    }
}

static void asio_handle_buffer_switch(long double_buf_index, ASIOBool /*direct_process*/, ASIOTime* time_info) noexcept { // keel-lint: ignore
    AsioStream* s = g_active_asio_stream.load(MemoryOrder::Acquire);
    if (!s || !s->rt) return;

    const u32 buf_idx = (double_buf_index == 0) ? 0u : 1u;
    if (s->rt->state.load(MemoryOrder::Acquire) != StreamState::Running) {
        // Always silence output double-buffers while stopped/stopping to prevent stale buffer looping.
        asio_zero_output_buffers(s, buf_idx);
        return;
    }

    const u32 frames = s->asio_buffer_frames;
    const u32 in_ch = s->rt->input_channels;
    const u32 out_ch = s->rt->output_channels;

    const u32 pend = s->pending_status.exchange(0, MemoryOrder::AcqRel);
    StreamStatus status = from_underlying<StreamStatus>(pend);

    u64 ts_ns = monotonic_ns();
    if (time_info && (time_info->timeInfo.flags & kSystemTimeValid) != 0) {
        const u64 hi = as<u64>(time_info->timeInfo.systemTime.hi);
        const u64 lo = as<u64>(time_info->timeInfo.systemTime.lo);
        const u64 driver_ts = (hi << 32u) | lo;
        if (driver_ts != 0) ts_ns = driver_ts;
    }

    CallbackResult res = CallbackResult::Continue;
    if (s->rt->high_precision_path) {
        const f64* const* in_ptrs = nullptr;
        if (in_ch > 0) {
            for (u32 c = 0; c < in_ch; ++c) {
                asio_channel_to_float<f64>(s->buffer_infos[c].buffers[buf_idx], s->in_types[c], frames,
                                           s->in_planar_f64.planes[c]);
            }
            in_ptrs = s->in_planar_f64.planes;
        }
        f64* const* out_ptrs = (out_ch > 0) ? s->out_planar_f64.planes : nullptr;
        res = s->rt->process_hardware_f64_planar(in_ptrs, out_ptrs, frames, status, ts_ns);
        if (out_ch > 0) {
            for (u32 c = 0; c < out_ch; ++c) {
                float_to_asio_channel<f64>(s->out_planar_f64.planes[c], frames,
                                           s->buffer_infos[in_ch + c].buffers[buf_idx], s->out_types[c]);
            }
        }
    } else {
        const f32* const* in_ptrs = nullptr;
        if (in_ch > 0) {
            for (u32 c = 0; c < in_ch; ++c) {
                asio_channel_to_float<f32>(s->buffer_infos[c].buffers[buf_idx], s->in_types[c], frames,
                                           s->in_planar.planes[c]);
            }
            in_ptrs = s->in_planar.planes;
        }
        f32* const* out_ptrs = (out_ch > 0) ? s->out_planar.planes : nullptr;
        res = s->rt->process_hardware_f32_planar(in_ptrs, out_ptrs, frames, status, ts_ns);
        if (out_ch > 0) {
            for (u32 c = 0; c < out_ch; ++c) {
                float_to_asio_channel<f32>(s->out_planar.planes[c], frames,
                                           s->buffer_infos[in_ch + c].buffers[buf_idx], s->out_types[c]);
            }
        }
    }

    if (s->use_output_ready && s->driver) {
        s->driver->outputReady();
    }

    if (res != CallbackResult::Continue) {
        s->callback_stop_requested.store(true, MemoryOrder::Release);
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    }
}

static void asio_buffer_switch_cb(long double_buf_index, ASIOBool direct_process) { // keel-lint: ignore
    asio_handle_buffer_switch(double_buf_index, direct_process, nullptr);
}

static ASIOTime* asio_buffer_switch_time_info_cb(ASIOTime* params,
                                                 long double_buf_index, // keel-lint: ignore
                                                 ASIOBool direct_process) {
    asio_handle_buffer_switch(double_buf_index, direct_process, params);
    return params;
}

static void asio_sample_rate_changed_cb(ASIOSampleRate new_rate) {
    AsioStream* s = g_active_asio_stream.load(MemoryOrder::Acquire);
    if (!s || !s->rt) return;
    s->rt->sample_rate = as<u32>(new_rate);
    s->pending_status.fetch_or(to_underlying(StreamStatus::SampleRateChanged), MemoryOrder::AcqRel);
    s->rt->notify_error(Error::ok(), StreamStatus::SampleRateChanged);
}

static long asio_message_cb(long selector, long value, void* /*message*/, double* /*opt*/) { // keel-lint: ignore
    AsioStream* s = g_active_asio_stream.load(MemoryOrder::Acquire);
    switch (selector) {
    case kAsioSelectorSupported:
        switch (value) {
        case kAsioEngineVersion:
        case kAsioResetRequest:
        case kAsioBufferSizeChange:
        case kAsioResyncRequest:
        case kAsioLatenciesChanged:
        case kAsioSupportsTimeInfo:
        case kAsioOverload:
            return 1;
        default:
            return 0;
        }
    case kAsioEngineVersion:
        return 2;
    case kAsioSupportsTimeInfo:
        return 1;
    case kAsioResetRequest:
        if (s && s->rt) {
            s->pending_status.fetch_or(to_underlying(StreamStatus::ResetRequested), MemoryOrder::AcqRel);
            s->rt->notify_error(Error(ErrorCode::IoError), StreamStatus::ResetRequested);
        }
        return 1;
    case kAsioResyncRequest:
        if (s && s->rt) {
            s->pending_status.fetch_or(to_underlying(StreamStatus::ClockDrift), MemoryOrder::AcqRel);
        }
        return 1;
    case kAsioOverload:
        if (s && s->rt) {
            s->pending_status.fetch_or(to_underlying(StreamStatus::OutputUnderflow), MemoryOrder::AcqRel);
        }
        return 1;
    case kAsioLatenciesChanged:
        if (s && s->driver && s->rt) {
            long in_lat = 0, out_lat = 0; // keel-lint: ignore
            if (s->driver->getLatencies(&in_lat, &out_lat) == ASE_OK) {
                s->rt->input_latency_frames.store(in_lat > 0 ? as<u32>(in_lat) : 0u, MemoryOrder::Relaxed);
                s->rt->output_latency_frames.store(out_lat > 0 ? as<u32>(out_lat) : 0u, MemoryOrder::Relaxed);
            }
        }
        return 1;
    case kAsioBufferSizeChange:
        if (s && s->rt) {
            s->pending_status.fetch_or(to_underlying(StreamStatus::ResetRequested), MemoryOrder::AcqRel);
            s->rt->notify_error(Error::ok(), StreamStatus::ResetRequested);
        }
        return 1;
    default:
        return 0;
    }
}

static ASIOCallbacks g_asio_callbacks = {
    &asio_buffer_switch_cb,
    &asio_sample_rate_changed_cb,
    &asio_message_cb,
    &asio_buffer_switch_time_info_cb,
};

static Result<void*> asio_create_context(Allocator* alloc) {
    void* mem = alloc->try_alloc_bytes(sizeof(AsioContext), alignof(AsioContext));
    if (!mem) return Error(ErrorCode::Overflow);
    AsioContext* ctx = new (mem) AsioContext{};
    ctx->alloc = alloc;
    if (FAILED(ctx->com.hr)) {
        const HRESULT hr = ctx->com.hr;
        ctx->~AsioContext();
        alloc->free_bytes(ctx, sizeof(AsioContext), alignof(AsioContext));
        return Error(ErrorCode::IoError, as<i32>(hr));
    }
    return static_cast<void*>(ctx);
}

static void asio_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    AsioContext* ctx = static_cast<AsioContext*>(raw_ctx);
    ctx->~AsioContext();
    alloc->free_bytes(ctx, sizeof(AsioContext), alignof(AsioContext));
}

static Result<Array<DeviceInfo>> asio_enumerate_devices(void* /*raw_ctx*/, Allocator* alloc) {
    Array<DeviceInfo> out(alloc);
    Array<RegisteredAsioDriver> reg_drivers = enumerate_asio_registry(alloc);

    LockGuard<Mutex> lock(g_asio_lifecycle_mutex);
    const bool busy = (g_active_asio_stream.load(MemoryOrder::Acquire) != nullptr);

    for (usize i = 0; i < reg_drivers.size(); ++i) {
        const auto& drv = reg_drivers[i];
        DeviceInfo info;
        info.id = drv.clsid_str.clone(alloc);
        info.name = drv.description.clone(alloc);
        info.backend = Backend::Asio;
        info.supports_exclusive = true;
        info.supports_loopback = false;
        info.is_default_input = (i == 0);
        info.is_default_output = (i == 0);

        if (!busy) {
            IASIO* asio = nullptr;
            if (SUCCEEDED(CoCreateInstance(drv.clsid, nullptr, CLSCTX_INPROC_SERVER, drv.clsid,
                                           reinterpret_cast<void**>(&asio))) &&
                asio) {
                if (asio->init(nullptr) == ASIOTrue) {
                    long in_ch = 0, out_ch = 0; // keel-lint: ignore
                    if (asio->getChannels(&in_ch, &out_ch) == ASE_OK) {
                        info.input_channels = (in_ch > 0) ? as<u32>(in_ch) : 0u;
                        info.output_channels = (out_ch > 0) ? as<u32>(out_ch) : 0u;
                        info.duplex_channels = min(info.input_channels, info.output_channels);
                    }

                    long min_sz = 0, max_sz = 0, pref_sz = 0, gran = 0; // keel-lint: ignore
                    if (asio->getBufferSize(&min_sz, &max_sz, &pref_sz, &gran) == ASE_OK) {
                        info.min_buffer_frames = (min_sz > 0) ? as<u32>(min_sz) : 0u;
                        info.max_buffer_frames = (max_sz > 0) ? as<u32>(max_sz) : 0u;
                        info.preferred_buffer_frames = (pref_sz > 0) ? as<u32>(pref_sz) : 0u;
                    }

                    ASIOSampleRate cur_sr = 0.0;
                    if (asio->getSampleRate(&cur_sr) == ASE_OK && cur_sr > 0.0) {
                        info.preferred_sample_rate = as<u32>(cur_sr);
                    }

                    static constexpr u32 kRates[] = {44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000};
                    for (u32 r : kRates) {
                        if (asio->canSampleRate(as<ASIOSampleRate>(r)) == ASE_OK) {
                            info.sample_rates.push_back(r);
                        }
                    }

                    info.input_channel_info = Array<ChannelInfo>(alloc);
                    info.input_channel_info.reserve(info.input_channels);
                    for (u32 c = 0; c < info.input_channels; ++c) {
                        ASIOChannelInfo ci{};
                        ci.channel = static_cast<long>(c); // keel-lint: ignore
                        ci.isInput = ASIOTrue;
                        if (asio->getChannelInfo(&ci) == ASE_OK) {
                            info.native_formats_mask |= asio_sample_type_bit(ci.type);
                            ChannelInfo out_ci;
                            out_ci.index = c;
                            out_ci.group = (ci.channelGroup > 0) ? as<u32>(ci.channelGroup) : 0u;
                            out_ci.is_input = true;
                            out_ci.name = String::from(StringRef(ci.name), alloc);
                            info.input_channel_info.push_back(move(out_ci));
                        }
                    }

                    info.output_channel_info = Array<ChannelInfo>(alloc);
                    info.output_channel_info.reserve(info.output_channels);
                    for (u32 c = 0; c < info.output_channels; ++c) {
                        ASIOChannelInfo ci{};
                        ci.channel = static_cast<long>(c); // keel-lint: ignore
                        ci.isInput = ASIOFalse;
                        if (asio->getChannelInfo(&ci) == ASE_OK) {
                            info.native_formats_mask |= asio_sample_type_bit(ci.type);
                            ChannelInfo out_ci;
                            out_ci.index = c;
                            out_ci.group = (ci.channelGroup > 0) ? as<u32>(ci.channelGroup) : 0u;
                            out_ci.is_input = false;
                            out_ci.name = String::from(StringRef(ci.name), alloc);
                            info.output_channel_info.push_back(move(out_ci));
                        }
                    }
                }
                asio->Release();
            }
        }

        out.push_back(move(info));
    }

    return out;
}

static bool resolve_asio_clsid(StringRef device_id, Allocator* alloc, CLSID& out_clsid) {
    Array<RegisteredAsioDriver> reg = enumerate_asio_registry(alloc);
    if (reg.empty()) return false;
    if (device_id.empty()) {
        out_clsid = reg[0].clsid;
        return true;
    }
    for (usize i = 0; i < reg.size(); ++i) {
        if (reg[i].clsid_str.as_ref() == device_id || reg[i].description.as_ref() == device_id ||
            reg[i].key_name.as_ref() == device_id) {
            out_clsid = reg[i].clsid;
            return true;
        }
    }
    Array<wchar_t> w = asio_utf8_to_wide(device_id, alloc);
    return SUCCEEDED(CLSIDFromString(w.data(), &out_clsid));
}

static Error asio_show_control_panel(void* /*raw_ctx*/, StringRef device_id) {
    LockGuard<Mutex> lock(g_asio_lifecycle_mutex);
    AsioStream* active = g_active_asio_stream.load(MemoryOrder::Acquire);
    if (active && active->driver) {
        return (active->driver->controlPanel() == ASE_OK) ? Error::ok() : Error(ErrorCode::IoError);
    }

    CLSID clsid{};
    if (!resolve_asio_clsid(device_id, default_allocator(), clsid)) {
        return Error(ErrorCode::NotFound);
    }
    IASIO* asio = nullptr;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid, reinterpret_cast<void**>(&asio))) ||
        !asio) {
        return Error(ErrorCode::IoError);
    }
    Error res = Error::ok();
    if (asio->init(nullptr) == ASIOTrue) {
        if (asio->controlPanel() != ASE_OK) res = Error(ErrorCode::NotSupported);
    } else {
        res = Error(ErrorCode::IoError);
    }
    asio->Release();
    return res;
}

static u32 choose_asio_buffer_size(u32 requested, long min_sz, long max_sz, long pref_sz, long gran) noexcept { // keel-lint: ignore
    const u32 lo = (min_sz > 0) ? as<u32>(min_sz) : 16u;
    const u32 hi = (max_sz >= min_sz && max_sz > 0) ? as<u32>(max_sz) : max(lo, 4096u);
    const u32 pref = (pref_sz > 0) ? as<u32>(pref_sz) : lo;
    if (gran == 0 || lo == hi) return pref;
    u32 target = clamp(requested, lo, hi);
    if (gran < 0) {
        const u64 p2_64 = bit_ceil(as<u64>(target));
        u32 p2 = (p2_64 > as<u64>(hi)) ? as<u32>(p2_64 >> 1u) : as<u32>(p2_64);
        return clamp(p2, lo, hi);
    }
    const u32 g = as<u32>(gran);
    const u32 steps = (target - lo) / g;
    return clamp(lo + steps * g, lo, hi);
}

static Result<void*> asio_open_stream(void* /*raw_ctx*/, StreamRuntime* rt, const StreamConfig& cfg) {
    if (cfg.input.loopback) return Error(ErrorCode::NotSupported);

    if (cfg.input.channels > 0 && cfg.output.channels > 0 && !cfg.input.device_id.empty() &&
        !cfg.output.device_id.empty() && cfg.input.device_id != cfg.output.device_id) {
        return Error(ErrorCode::InvalidArgument);
    }

    LockGuard<Mutex> lock(g_asio_lifecycle_mutex);
    if (g_active_asio_stream.load(MemoryOrder::Acquire) != nullptr) {
        return Error(ErrorCode::AlreadyExists);
    }

    Allocator* alloc = rt->alloc;
    const StringRef target_id = !cfg.output.device_id.empty() ? cfg.output.device_id : cfg.input.device_id;
    CLSID clsid{};
    if (!resolve_asio_clsid(target_id, alloc, clsid)) {
        return Error(ErrorCode::NotFound);
    }

    void* mem = alloc->try_alloc_bytes(sizeof(AsioStream), alignof(AsioStream));
    if (!mem) return Error(ErrorCode::Overflow);
    AsioStream* s = new (mem) AsioStream{};
    s->alloc = alloc;
    s->rt = rt;

    IASIO* driver = nullptr;
    HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid, reinterpret_cast<void**>(&driver));
    if (FAILED(hr) || !driver) {
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::IoError, as<i32>(hr));
    }
    s->driver = driver;

    if (driver->init(nullptr) != ASIOTrue) {
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::IoError);
    }

    long max_in = 0, max_out = 0; // keel-lint: ignore
    if (driver->getChannels(&max_in, &max_out) != ASE_OK) {
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::IoError);
    }
    if (cfg.input.channels > 0 && cfg.input.first_channel + cfg.input.channels > as<u32>(max_in)) {
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::OutOfRange);
    }
    if (cfg.output.channels > 0 && cfg.output.first_channel + cfg.output.channels > as<u32>(max_out)) {
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::OutOfRange);
    }

    // Avoid unnecessary setSampleRate resets if hardware is already clocked at the requested rate.
    ASIOSampleRate cur_sr = 0.0;
    const bool sr_already_matches =
        (driver->getSampleRate(&cur_sr) == ASE_OK && keel::abs(as<f64>(cur_sr) - as<f64>(cfg.sample_rate)) < 0.5);
    if (!sr_already_matches) {
        if (driver->canSampleRate(as<ASIOSampleRate>(cfg.sample_rate)) != ASE_OK) {
            driver->Release();
            s->~AsioStream();
            alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
            return Error(ErrorCode::NotSupported);
        }
        if (driver->setSampleRate(as<ASIOSampleRate>(cfg.sample_rate)) != ASE_OK) {
            driver->Release();
            s->~AsioStream();
            alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
            return Error(ErrorCode::IoError);
        }
    }

    long min_sz = 0, max_sz = 0, pref_sz = 0, gran = 0; // keel-lint: ignore
    if (driver->getBufferSize(&min_sz, &max_sz, &pref_sz, &gran) != ASE_OK) {
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::IoError);
    }
    const u32 asio_frames = choose_asio_buffer_size(cfg.buffer_frames, min_sz, max_sz, pref_sz, gran);
    if (!cfg.fixed_block_size) {
        rt->buffer_frames = asio_frames;
    }

    s->asio_buffer_frames = asio_frames;
    s->total_asio_channels = cfg.input.channels + cfg.output.channels;

    bool buf_ok = rt->prepare_buffers(asio_frames);
    if (rt->high_precision_path) {
        buf_ok = buf_ok && (cfg.input.channels == 0 || s->in_planar_f64.init(cfg.input.channels, asio_frames, alloc));
        buf_ok = buf_ok && (cfg.output.channels == 0 || s->out_planar_f64.init(cfg.output.channels, asio_frames, alloc));
    } else {
        buf_ok = buf_ok && (cfg.input.channels == 0 || s->in_planar.init(cfg.input.channels, asio_frames, alloc));
        buf_ok = buf_ok && (cfg.output.channels == 0 || s->out_planar.init(cfg.output.channels, asio_frames, alloc));
    }
    if (!buf_ok) {
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::Overflow);
    }

    u32 idx = 0;
    for (u32 c = 0; c < cfg.input.channels; ++c) {
        s->buffer_infos[idx].isInput = ASIOTrue;
        s->buffer_infos[idx].channelNum = static_cast<long>(cfg.input.first_channel + c); // keel-lint: ignore
        s->buffer_infos[idx].buffers[0] = nullptr;
        s->buffer_infos[idx].buffers[1] = nullptr;
        ++idx;
    }
    for (u32 c = 0; c < cfg.output.channels; ++c) {
        s->buffer_infos[idx].isInput = ASIOFalse;
        s->buffer_infos[idx].channelNum = static_cast<long>(cfg.output.first_channel + c); // keel-lint: ignore
        s->buffer_infos[idx].buffers[0] = nullptr;
        s->buffer_infos[idx].buffers[1] = nullptr;
        ++idx;
    }

    g_active_asio_stream.store(s, MemoryOrder::Release);
    const ASIOError cerr = driver->createBuffers(s->buffer_infos, static_cast<long>(s->total_asio_channels), // keel-lint: ignore
                                                 static_cast<long>(asio_frames), &g_asio_callbacks);          // keel-lint: ignore
    if (cerr != ASE_OK) {
        g_active_asio_stream.store(nullptr, MemoryOrder::Release);
        driver->Release();
        s->~AsioStream();
        alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
        return Error(ErrorCode::IoError, as<i32>(cerr));
    }
    s->buffers_created = true;

    for (u32 c = 0; c < cfg.input.channels; ++c) {
        ASIOChannelInfo ci{};
        ci.channel = static_cast<long>(cfg.input.first_channel + c); // keel-lint: ignore
        ci.isInput = ASIOTrue;
        s->in_types[c] = (driver->getChannelInfo(&ci) == ASE_OK) ? ci.type : ASIOSTInt32LSB;
    }
    for (u32 c = 0; c < cfg.output.channels; ++c) {
        ASIOChannelInfo ci{};
        ci.channel = static_cast<long>(cfg.output.first_channel + c); // keel-lint: ignore
        ci.isInput = ASIOFalse;
        s->out_types[c] = (driver->getChannelInfo(&ci) == ASE_OK) ? ci.type : ASIOSTInt32LSB;
    }

    long in_lat = 0, out_lat = 0; // keel-lint: ignore
    if (driver->getLatencies(&in_lat, &out_lat) == ASE_OK) {
        rt->input_latency_frames.store(in_lat > 0 ? as<u32>(in_lat) : 0u, MemoryOrder::Relaxed);
        rt->output_latency_frames.store(out_lat > 0 ? as<u32>(out_lat) : 0u, MemoryOrder::Relaxed);
    }

    s->use_output_ready = cfg.minimize_latency && (driver->outputReady() == ASE_OK);
    return static_cast<void*>(s);
}

static Error asio_start_stream(void* raw_stream) {
    AsioStream* s = static_cast<AsioStream*>(raw_stream);
    if (!s || !s->driver) return Error(ErrorCode::InvalidArgument);
    s->rt->reset_rt_state();
    s->pending_status.store(0, MemoryOrder::Relaxed);
    s->callback_stop_requested.store(false, MemoryOrder::Relaxed);
    // Pre-silence both ASIO output buffer halves before start().
    asio_zero_output_buffers(s, 0);
    asio_zero_output_buffers(s, 1);
    s->rt->state.store(StreamState::Running, MemoryOrder::Release);
    const ASIOError err = s->driver->start();
    if (err != ASE_OK) {
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
        return Error(ErrorCode::IoError, as<i32>(err));
    }
    return Error::ok();
}

static Error asio_stop_stream(void* raw_stream) {
    AsioStream* s = static_cast<AsioStream*>(raw_stream);
    if (!s || !s->driver) return Error(ErrorCode::InvalidArgument);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    (void)s->driver->stop();
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static void asio_close_stream(void* raw_stream, Allocator* alloc) {
    if (!raw_stream) return;
    LockGuard<Mutex> lock(g_asio_lifecycle_mutex);
    AsioStream* s = static_cast<AsioStream*>(raw_stream);
    if (s->driver) {
        s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
        (void)s->driver->stop();
        if (s->buffers_created) {
            (void)s->driver->disposeBuffers();
            s->buffers_created = false;
        }
        if (g_active_asio_stream.load(MemoryOrder::Acquire) == s) {
            g_active_asio_stream.store(nullptr, MemoryOrder::Release);
        }
        s->driver->Release();
        s->driver = nullptr;
    }
    s->rt->state.store(StreamState::Closed, MemoryOrder::Release);
    s->~AsioStream();
    alloc->free_bytes(s, sizeof(AsioStream), alignof(AsioStream));
}

static constexpr BackendOps kAsioBackendOps = {
    Backend::Asio,
    &asio_create_context,
    &asio_destroy_context,
    &asio_enumerate_devices,
    nullptr,
    &asio_show_control_panel,
    &asio_open_stream,
    &asio_start_stream,
    &asio_stop_stream,
    &asio_stop_stream,
    &asio_close_stream,
    nullptr,
};

} // namespace

const BackendOps* get_asio_backend() noexcept { return &kAsioBackendOps; }

} // namespace keel::audiodevice::detail

#endif // KEEL_AUDIODEVICE_HAS_ASIO
