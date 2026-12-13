#if defined(KEEL_AUDIODEVICE_HAS_WASAPI)

#include "audiodevice_internal.h"

#include "keel/dynlib.h"
#include "keel/format.h"
#include "keel/thread.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <initguid.h>
#include <objbase.h>
#include <propidl.h>
#include <propkeydef.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>

namespace keel::audiodevice::detail {

namespace {

static constexpr u64 kRefTimesPerSec = 10000000ULL;

struct ComScope {
    bool should_uninit = false;
    HRESULT hr = S_OK;

    ComScope() noexcept {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            hr = S_OK;
            should_uninit = false;
        }
    }

    ~ComScope() noexcept {
        if (should_uninit) {
            CoUninitialize();
        }
    }
};

static String wide_to_utf8(const wchar_t* wstr, Allocator* alloc) {
    if (!wstr || wstr[0] == L'\0') return String(alloc);
    const i32 needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr); // keel-lint: ignore
    if (needed <= 1) return String(alloc);
    String out(alloc);
    out.resize(as<usize>(needed - 1));
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr); // keel-lint: ignore
    return out;
}

static Array<wchar_t> utf8_to_wide(StringRef s, Allocator* alloc) {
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

static Error hresult_to_error(HRESULT hr) noexcept {
    if (SUCCEEDED(hr)) return Error::ok();
    switch (hr) {
    case E_OUTOFMEMORY:
        return Error(ErrorCode::Overflow, as<i32>(hr));
    case E_INVALIDARG:
        return Error(ErrorCode::InvalidArgument, as<i32>(hr));
    case E_NOTFOUND:
    case AUDCLNT_E_DEVICE_INVALIDATED:
        return Error(ErrorCode::NotFound, as<i32>(hr));
    case AUDCLNT_E_DEVICE_IN_USE:
    case AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED:
    case E_ACCESSDENIED:
        return Error(ErrorCode::PermissionDenied, as<i32>(hr));
    case AUDCLNT_E_UNSUPPORTED_FORMAT:
        return Error(ErrorCode::NotSupported, as<i32>(hr));
    default:
        return Error(ErrorCode::IoError, as<i32>(hr));
    }
}

enum class WasapiSampleKind : u8 {
    F32 = 0,
    I16,
    I24Packed,
    I24In32,
    I32,
};

struct WasapiFormatDesc {
    WasapiSampleKind kind = WasapiSampleKind::F32;
    u32 channels = 0;
    u32 sample_rate = 0;
    u32 bytes_per_sample = 4;
    u32 frame_bytes = 0;
};

static bool parse_wave_format(const WAVEFORMATEX* wfx, WasapiFormatDesc& out) noexcept {
    if (!wfx || wfx->nChannels == 0 || wfx->nSamplesPerSec == 0) return false;
    out.channels = as<u32>(wfx->nChannels);
    out.sample_rate = as<u32>(wfx->nSamplesPerSec);
    out.bytes_per_sample = as<u32>(wfx->wBitsPerSample / 8u);
    out.frame_bytes = as<u32>(wfx->nBlockAlign);

    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) {
        out.kind = WasapiSampleKind::F32;
        return true;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16) {
            out.kind = WasapiSampleKind::I16;
            return true;
        }
        if (wfx->wBitsPerSample == 24) {
            out.kind = WasapiSampleKind::I24Packed;
            return true;
        }
        if (wfx->wBitsPerSample == 32) {
            out.kind = WasapiSampleKind::I32;
            return true;
        }
        return false;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wfx->wBitsPerSample == 32) {
            out.kind = WasapiSampleKind::F32;
            return true;
        }
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (wfx->wBitsPerSample == 16) {
                out.kind = WasapiSampleKind::I16;
                return true;
            }
            if (wfx->wBitsPerSample == 24) {
                out.kind = WasapiSampleKind::I24Packed;
                return true;
            }
            if (wfx->wBitsPerSample == 32) {
                out.kind = (ext->Samples.wValidBitsPerSample == 24) ? WasapiSampleKind::I24In32 : WasapiSampleKind::I32;
                return true;
            }
        }
    }
    return false;
}

static u32 default_channel_mask(u32 channels) noexcept {
    switch (channels) {
    case 1:
        return SPEAKER_FRONT_CENTER;
    case 2:
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    case 4:
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
    case 6:
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
               SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
    case 8:
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
               SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT | SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
    default:
        return 0; // Unspecified / discrete multichannel mapping
    }
}

static WAVEFORMATEXTENSIBLE make_wave_extensible(u32 channels, u32 sample_rate, WasapiSampleKind kind) noexcept {
    WAVEFORMATEXTENSIBLE ext{};
    ext.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    ext.Format.nChannels = static_cast<WORD>(channels);
    ext.Format.nSamplesPerSec = static_cast<DWORD>(sample_rate);
    ext.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    ext.dwChannelMask = static_cast<DWORD>(default_channel_mask(channels));

    switch (kind) {
    case WasapiSampleKind::F32:
        ext.Format.wBitsPerSample = 32;
        ext.Samples.wValidBitsPerSample = 32;
        ext.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        break;
    case WasapiSampleKind::I32:
        ext.Format.wBitsPerSample = 32;
        ext.Samples.wValidBitsPerSample = 32;
        ext.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    case WasapiSampleKind::I24In32:
        ext.Format.wBitsPerSample = 32;
        ext.Samples.wValidBitsPerSample = 24;
        ext.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    case WasapiSampleKind::I24Packed:
        ext.Format.wBitsPerSample = 24;
        ext.Samples.wValidBitsPerSample = 24;
        ext.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    case WasapiSampleKind::I16:
        ext.Format.wBitsPerSample = 16;
        ext.Samples.wValidBitsPerSample = 16;
        ext.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    }

    ext.Format.nBlockAlign = static_cast<WORD>((ext.Format.nChannels * ext.Format.wBitsPerSample) / 8u);
    ext.Format.nAvgBytesPerSec = ext.Format.nSamplesPerSec * ext.Format.nBlockAlign;
    return ext;
}

static void deinterleave_wasapi_to_planar(const u8* src,
                                          const WasapiFormatDesc& fmt,
                                          u32 first_channel,
                                          u32 user_channels,
                                          u32 frames,
                                          f32* const* dst_planes) noexcept {
    if (!src || !dst_planes || frames == 0 || user_channels == 0) return;
    const usize fbytes = as<usize>(fmt.frame_bytes);
    const usize sbytes = as<usize>(fmt.bytes_per_sample);

    for (u32 f = 0; f < frames; ++f) {
        const u8* row = src + as<usize>(f) * fbytes;
        for (u32 c = 0; c < user_channels; ++c) {
            const u32 hw_ch = first_channel + c;
            if (hw_ch >= fmt.channels) {
                dst_planes[c][f] = 0.0f;
                continue;
            }
            const u8* sp = row + as<usize>(hw_ch) * sbytes;
            f32 val = 0.0f;
            switch (fmt.kind) {
            case WasapiSampleKind::F32:
                mem_copy(&val, sp, sizeof(val));
                break;
            case WasapiSampleKind::I16: {
                i16 v = 0;
                mem_copy(&v, sp, sizeof(v));
                val = as<f32>(v) * (1.0f / 32768.0f);
                break;
            }
            case WasapiSampleKind::I24Packed: {
                u32 u = as<u32>(sp[0]) | (as<u32>(sp[1]) << 8u) | (as<u32>(sp[2]) << 16u);
                if ((u & 0x00800000u) != 0) u |= 0xFF000000u;
                val = as<f32>(as<i32>(u)) * (1.0f / 8388608.0f);
                break;
            }
            case WasapiSampleKind::I24In32:
            case WasapiSampleKind::I32: {
                i32 v = 0;
                mem_copy(&v, sp, sizeof(v));
                val = as<f32>(as<f64>(v) * (1.0 / 2147483648.0));
                break;
            }
            }
            dst_planes[c][f] = val;
        }
    }
}

static void interleave_planar_to_wasapi(const f32* const* src_planes,
                                        u32 first_channel,
                                        u32 user_channels,
                                        u32 frames,
                                        u8* dst,
                                        const WasapiFormatDesc& fmt) noexcept {
    if (!dst || frames == 0) return;
    const usize fbytes = as<usize>(fmt.frame_bytes);
    const usize sbytes = as<usize>(fmt.bytes_per_sample);

    if (first_channel > 0 || user_channels < fmt.channels) {
        mem_zero(dst, as<usize>(frames) * fbytes);
    }

    for (u32 f = 0; f < frames; ++f) {
        u8* row = dst + as<usize>(f) * fbytes;
        for (u32 c = 0; c < user_channels; ++c) {
            const u32 hw_ch = first_channel + c;
            if (hw_ch >= fmt.channels) continue;
            const f32 s = (src_planes && src_planes[c]) ? src_planes[c][f] : 0.0f;
            u8* dp = row + as<usize>(hw_ch) * sbytes;
            switch (fmt.kind) {
            case WasapiSampleKind::F32:
                mem_copy(dp, &s, sizeof(s));
                break;
            case WasapiSampleKind::I16: {
                f64 scaled = is_nan(s) ? 0.0 : clamp(as<f64>(s) * 32768.0, -32768.0, 32767.0);
                const i16 v = as<i16>(round_i32(scaled));
                mem_copy(dp, &v, sizeof(v));
                break;
            }
            case WasapiSampleKind::I24Packed: {
                f64 scaled = is_nan(s) ? 0.0 : clamp(as<f64>(s) * 8388608.0, -8388608.0, 8388607.0);
                const u32 u = as<u32>(round_i32(scaled));
                dp[0] = as<u8>(u & 0xFFu);
                dp[1] = as<u8>((u >> 8u) & 0xFFu);
                dp[2] = as<u8>((u >> 16u) & 0xFFu);
                break;
            }
            case WasapiSampleKind::I24In32: {
                f64 scaled = is_nan(s) ? 0.0 : clamp(as<f64>(s) * 8388608.0, -8388608.0, 8388607.0);
                const i32 v = round_i32(scaled) << 8;
                mem_copy(dp, &v, sizeof(v));
                break;
            }
            case WasapiSampleKind::I32: {
                f64 scaled = is_nan(s) ? 0.0 : clamp(as<f64>(s) * 2147483648.0, -2147483648.0, 2147483647.0);
                const i32 v = as<i32>(round_i64(scaled));
                mem_copy(dp, &v, sizeof(v));
                break;
            }
            }
        }
    }
}

struct MmcssScope {
    using SetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using RevertFn = BOOL(WINAPI*)(HANDLE);

    DynLib avrt;
    HANDLE handle = nullptr;
    RevertFn revert_fn = nullptr;

    explicit MmcssScope(bool enable) noexcept {
        if (!enable) return;
        auto lib_res = DynLib::open("avrt.dll");
        if (lib_res.is_err()) return;
        avrt = move(lib_res.value());
        SetFn set_fn = avrt.symbol<SetFn>("AvSetMmThreadCharacteristicsW");
        revert_fn = avrt.symbol<RevertFn>("AvRevertMmThreadCharacteristics");
        if (set_fn) {
            DWORD task_index = 0; // keel-lint: ignore
            handle = set_fn(L"Pro Audio", &task_index);
        }
    }

    ~MmcssScope() noexcept {
        if (handle && revert_fn) {
            revert_fn(handle);
        }
    }
};

struct WasapiContext;

class WasapiNotificationClient final : public IMMNotificationClient {
public:
    explicit WasapiNotificationClient(WasapiContext* owner) noexcept : m_owner(owner) {}

    void detach() noexcept { m_detached.store(true, MemoryOrder::Release); }

    ULONG STDMETHODCALLTYPE AddRef() override { // keel-lint: ignore
        return static_cast<ULONG>(m_ref.fetch_add(1, MemoryOrder::Relaxed) + 1u); // keel-lint: ignore
    }

    ULONG STDMETHODCALLTYPE Release() override { // keel-lint: ignore
        const u32 next = m_ref.fetch_sub(1, MemoryOrder::AcqRel) - 1u;
        return static_cast<ULONG>(next); // keel-lint: ignore
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            AddRef();
            *ppv = static_cast<IMMNotificationClient*>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override; // keel-lint: ignore
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) override;
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override;
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) override;
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR pwstrDeviceId, const PROPERTYKEY key) override;

private:
    WasapiContext* m_owner = nullptr;
    Atomic<u32> m_ref{1};
    Atomic<bool> m_detached{false};
};

struct WasapiContext {
    Allocator* alloc = nullptr;
    ComScope com;
    IMMDeviceEnumerator* enumerator = nullptr;
    WasapiNotificationClient* notifier = nullptr;
    bool notifier_registered = false;
    Mutex cb_mutex;
    DeviceChangeCallback change_cb;

    void dispatch_event(DeviceEvent ev, LPCWSTR wide_id) noexcept {
        String id = wide_to_utf8(wide_id, alloc);
        LockGuard<Mutex> lock(cb_mutex);
        if (change_cb) {
            change_cb(ev, id.as_ref());
        }
    }
};

HRESULT STDMETHODCALLTYPE WasapiNotificationClient::OnDeviceStateChanged(LPCWSTR pwstrDeviceId,
                                                                         DWORD dwNewState) { // keel-lint: ignore
    if (!m_owner || m_detached.load(MemoryOrder::Acquire)) return S_OK;
    if (dwNewState == DEVICE_STATE_ACTIVE) {
        m_owner->dispatch_event(DeviceEvent::Added, pwstrDeviceId);
    } else {
        m_owner->dispatch_event(DeviceEvent::Removed, pwstrDeviceId);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiNotificationClient::OnDeviceAdded(LPCWSTR pwstrDeviceId) {
    if (m_owner && !m_detached.load(MemoryOrder::Acquire)) m_owner->dispatch_event(DeviceEvent::Added, pwstrDeviceId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiNotificationClient::OnDeviceRemoved(LPCWSTR pwstrDeviceId) {
    if (m_owner && !m_detached.load(MemoryOrder::Acquire)) m_owner->dispatch_event(DeviceEvent::Removed, pwstrDeviceId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiNotificationClient::OnDefaultDeviceChanged(EDataFlow flow,
                                                                           ERole role,
                                                                           LPCWSTR pwstrDefaultDeviceId) {
    if (!m_owner || m_detached.load(MemoryOrder::Acquire) || role != eConsole) return S_OK;
    const DeviceEvent ev = (flow == eRender) ? DeviceEvent::DefaultOutputChanged : DeviceEvent::DefaultInputChanged;
    m_owner->dispatch_event(ev, pwstrDefaultDeviceId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiNotificationClient::OnPropertyValueChanged(LPCWSTR pwstrDeviceId,
                                                                           const PROPERTYKEY /*key*/) {
    if (m_owner && !m_detached.load(MemoryOrder::Acquire)) {
        m_owner->dispatch_event(DeviceEvent::PropertyChanged, pwstrDeviceId);
    }
    return S_OK;
}

static String get_default_endpoint_id(IMMDeviceEnumerator* enumerator, EDataFlow flow, Allocator* alloc) {
    IMMDevice* dev = nullptr;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &dev)) || !dev) {
        return String(alloc);
    }
    LPWSTR wid = nullptr;
    String id(alloc);
    if (SUCCEEDED(dev->GetId(&wid)) && wid) {
        id = wide_to_utf8(wid, alloc);
        CoTaskMemFree(wid);
    }
    dev->Release();
    return id;
}

static bool populate_wasapi_device(IMMDevice* dev,
                                   EDataFlow flow,
                                   StringRef default_id,
                                   Allocator* alloc,
                                   DeviceInfo& info) {
    LPWSTR wid = nullptr;
    if (FAILED(dev->GetId(&wid)) || !wid) return false;
    info.id = wide_to_utf8(wid, alloc);
    CoTaskMemFree(wid);

    info.backend = Backend::Wasapi;
    info.supports_exclusive = true;
    info.supports_loopback = (flow == eRender);
    info.is_default_output = (flow == eRender) && (info.id.as_ref() == default_id);
    info.is_default_input = (flow == eCapture) && (info.id.as_ref() == default_id);

    IPropertyStore* props = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            info.name = wide_to_utf8(pv.pwszVal, alloc);
        }
        PropVariantClear(&pv);
        props->Release();
    }
    if (info.name.empty()) {
        info.name = info.id.clone(alloc);
    }

    IAudioClient* client = nullptr;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) &&
        client) {
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
            const u32 ch = as<u32>(mix->nChannels);
            const u32 sr = as<u32>(mix->nSamplesPerSec);
            if (flow == eRender) {
                info.output_channels = ch;
            } else {
                info.input_channels = ch;
            }
            info.preferred_sample_rate = sr;
            info.sample_rates.push_back(sr);

            WasapiFormatDesc fdesc{};
            if (parse_wave_format(mix, fdesc)) {
                if (fdesc.kind == WasapiSampleKind::F32) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::F32);
                } else if (fdesc.kind == WasapiSampleKind::I16) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I16);
                } else if (fdesc.kind == WasapiSampleKind::I24Packed) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I24);
                } else {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I32);
                }
            }

            // Probe IAudioClient3 low-latency period range when available (Windows 10+).
            IAudioClient3* client3 = nullptr;
            if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&client3))) &&
                client3) {
                UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0; // keel-lint: ignore
                if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix, &def_p, &fund_p, &min_p, &max_p))) {
                    info.min_buffer_frames = as<u32>(min_p);
                    info.max_buffer_frames = as<u32>(max_p);
                    info.preferred_buffer_frames = as<u32>(def_p);
                }
                client3->Release();
            }

            if (info.preferred_buffer_frames == 0) {
                REFERENCE_TIME def_rt = 0;
                REFERENCE_TIME min_rt = 0;
                if (SUCCEEDED(client->GetDevicePeriod(&def_rt, &min_rt)) && sr > 0) {
                    info.preferred_buffer_frames =
                        as<u32>((as<u64>(def_rt) * as<u64>(sr) + kRefTimesPerSec - 1ULL) / kRefTimesPerSec);
                    info.min_buffer_frames =
                        as<u32>((as<u64>(min_rt) * as<u64>(sr) + kRefTimesPerSec - 1ULL) / kRefTimesPerSec);
                    info.max_buffer_frames = max(info.preferred_buffer_frames * 4u, 4096u);
                }
            }

            // Probe common exclusive sample rates and PCM formats.
            static constexpr u32 kProbeRates[] = {44100, 48000, 88200, 96000, 176400, 192000};
            for (u32 rate : kProbeRates) {
                bool already = false;
                for (usize i = 0; i < info.sample_rates.size(); ++i) {
                    if (info.sample_rates[i] == rate) {
                        already = true;
                        break;
                    }
                }
                if (already) continue;
                WAVEFORMATEXTENSIBLE probe = make_wave_extensible(ch, rate, WasapiSampleKind::F32);
                HRESULT hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &probe.Format, nullptr);
                if (hr != S_OK) {
                    probe = make_wave_extensible(ch, rate, WasapiSampleKind::I24In32);
                    hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &probe.Format, nullptr);
                }
                if (hr != S_OK) {
                    probe = make_wave_extensible(ch, rate, WasapiSampleKind::I16);
                    hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &probe.Format, nullptr);
                }
                if (hr == S_OK && info.sample_rates.size() < 16) {
                    info.sample_rates.push_back(rate);
                }
            }

            // Probe native exclusive formats at preferred rate.
            if (sr > 0 && ch > 0) {
                WAVEFORMATEXTENSIBLE p16 = make_wave_extensible(ch, sr, WasapiSampleKind::I16);
                if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &p16.Format, nullptr) == S_OK) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I16);
                }
                WAVEFORMATEXTENSIBLE p24 = make_wave_extensible(ch, sr, WasapiSampleKind::I24Packed);
                if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &p24.Format, nullptr) == S_OK) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I24);
                }
                WAVEFORMATEXTENSIBLE p32 = make_wave_extensible(ch, sr, WasapiSampleKind::I32);
                if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &p32.Format, nullptr) == S_OK) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::I32);
                }
                WAVEFORMATEXTENSIBLE pf32 = make_wave_extensible(ch, sr, WasapiSampleKind::F32);
                if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &pf32.Format, nullptr) == S_OK) {
                    info.native_formats_mask |= sample_format_bit(SampleFormat::F32);
                }
            }

            CoTaskMemFree(mix);
        }
        client->Release();
    }

    return true;
}

struct WasapiEndpointState {
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render_client = nullptr;
    IAudioCaptureClient* capture_client = nullptr;
    HANDLE event_handle = nullptr;
    WasapiFormatDesc format{};
    u32 hw_buffer_frames = 0;
    u32 period_frames = 0;
    u32 first_channel = 0;
    u32 user_channels = 0;
    bool is_loopback = false;
    bool event_driven = true;

    void release() noexcept {
        if (render_client) {
            render_client->Release();
            render_client = nullptr;
        }
        if (capture_client) {
            capture_client->Release();
            capture_client = nullptr;
        }
        if (client) {
            client->Release();
            client = nullptr;
        }
        if (device) {
            device->Release();
            device = nullptr;
        }
        if (event_handle) {
            CloseHandle(event_handle);
            event_handle = nullptr;
        }
    }
};

struct WasapiStream {
    ComScope com; // Keeps COM valid even if AudioContext is destroyed before AudioStream
    Allocator* alloc = nullptr;
    StreamRuntime* rt = nullptr;

    WasapiEndpointState out_ep;
    WasapiEndpointState in_ep;

    PlanarF32Buffer render_planar;
    PlanarF32Buffer capture_planar;
    PlanarF32Buffer duplex_in_planar;
    AudioRingBuffer duplex_ring;

    Atomic<bool> duplex_primed{false};
    Atomic<bool> stop_flag{false};
    Thread render_thread;
    Thread capture_thread;
};

static Error open_wasapi_endpoint(IMMDeviceEnumerator* enumerator,
                                  EDataFlow flow,
                                  const ChannelSelection& sel,
                                  u32 requested_rate,
                                  u32 requested_frames,
                                  ShareMode share_mode,
                                  bool minimize_latency,
                                  Allocator* alloc,
                                  WasapiEndpointState& ep) {
    ep.first_channel = sel.first_channel;
    ep.user_channels = sel.channels;
    ep.is_loopback = (flow == eCapture && sel.loopback);
    const EDataFlow actual_flow = ep.is_loopback ? eRender : flow;

    HRESULT hr = S_OK;
    if (sel.device_id.empty()) {
        hr = enumerator->GetDefaultAudioEndpoint(actual_flow, eConsole, &ep.device);
    } else {
        Array<wchar_t> wid = utf8_to_wide(sel.device_id, alloc);
        hr = enumerator->GetDevice(wid.data(), &ep.device);
    }
    if (FAILED(hr) || !ep.device) {
        return hresult_to_error(hr);
    }

    hr = ep.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ep.client));
    if (FAILED(hr) || !ep.client) {
        ep.release();
        return hresult_to_error(hr);
    }

    const bool use_exclusive = (share_mode == ShareMode::Exclusive && !ep.is_loopback);
    ep.event_driven = !ep.is_loopback;

    if (!use_exclusive) {
        WAVEFORMATEX* mix = nullptr;
        hr = ep.client->GetMixFormat(&mix);
        if (FAILED(hr) || !mix) {
            ep.release();
            return hresult_to_error(hr);
        }

        const u32 hw_channels = as<u32>(mix->nChannels);
        if (sel.first_channel + sel.channels > hw_channels) {
            CoTaskMemFree(mix);
            ep.release();
            return Error(ErrorCode::OutOfRange);
        }

        const bool rate_matches = (as<u32>(mix->nSamplesPerSec) == requested_rate);
        WAVEFORMATEXTENSIBLE custom_fmt = make_wave_extensible(hw_channels, requested_rate, WasapiSampleKind::F32);
        const WAVEFORMATEX* chosen_fmt = rate_matches ? mix : &custom_fmt.Format;

        if (!parse_wave_format(chosen_fmt, ep.format)) {
            chosen_fmt = &custom_fmt.Format;
            keel::discard(parse_wave_format(chosen_fmt, ep.format));
        }

        bool initialized = false;
        if (minimize_latency && !ep.is_loopback && rate_matches) {
            IAudioClient3* client3 = nullptr;
            if (SUCCEEDED(ep.client->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&client3))) &&
                client3) {
                UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0; // keel-lint: ignore
                if (SUCCEEDED(client3->GetSharedModeEnginePeriod(chosen_fmt, &def_p, &fund_p, &min_p, &max_p)) &&
                    fund_p > 0) {
                    u32 period = clamp(requested_frames, as<u32>(min_p), as<u32>(max_p));
                    const u32 rem = (period - as<u32>(min_p)) % as<u32>(fund_p);
                    if (rem != 0) period -= rem;
                    hr = client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, chosen_fmt,
                                                              nullptr);
                    if (SUCCEEDED(hr)) {
                        ep.period_frames = period;
                        initialized = true;
                    }
                }
                client3->Release();
            }
        }

        if (!initialized) {
            DWORD flags = 0; // keel-lint: ignore
            if (ep.is_loopback) {
                flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
            } else {
                flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
            }
            if (!rate_matches) {
                flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            }

            REFERENCE_TIME def_rt = 0;
            REFERENCE_TIME min_rt = 0;
            keel::discard(ep.client->GetDevicePeriod(&def_rt, &min_rt));
            REFERENCE_TIME req_rt =
                static_cast<REFERENCE_TIME>((as<u64>(requested_frames) * kRefTimesPerSec) / as<u64>(requested_rate));
            if (ep.is_loopback && req_rt < def_rt * 2) {
                req_rt = def_rt * 2;
            }
            hr = ep.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, req_rt, 0, chosen_fmt, nullptr);
            if (FAILED(hr)) {
                CoTaskMemFree(mix);
                ep.release();
                return hresult_to_error(hr);
            }
            ep.period_frames =
                as<u32>((as<u64>(def_rt) * as<u64>(requested_rate) + kRefTimesPerSec - 1ULL) / kRefTimesPerSec);
        }

        CoTaskMemFree(mix);
    } else {
        // Exclusive mode: probe native multichannel formats (F32 -> I32 -> I24In32 -> I24Packed -> I16)
        const u32 min_hw_ch = sel.first_channel + sel.channels;
        static constexpr WasapiSampleKind kKinds[] = {
            WasapiSampleKind::F32,
            WasapiSampleKind::I32,
            WasapiSampleKind::I24In32,
            WasapiSampleKind::I24Packed,
            WasapiSampleKind::I16,
        };

        WAVEFORMATEXTENSIBLE chosen{};
        bool found_fmt = false;
        for (WasapiSampleKind k : kKinds) {
            WAVEFORMATEXTENSIBLE cand = make_wave_extensible(min_hw_ch, requested_rate, k);
            if (ep.client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &cand.Format, nullptr) == S_OK) {
                chosen = cand;
                found_fmt = true;
                break;
            }
        }
        if (!found_fmt) {
            // Try mix channel count if driver only accepts its full channel width in exclusive mode.
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(ep.client->GetMixFormat(&mix)) && mix) {
                const u32 mix_ch = as<u32>(mix->nChannels);
                CoTaskMemFree(mix);
                if (mix_ch >= min_hw_ch) {
                    for (WasapiSampleKind k : kKinds) {
                        WAVEFORMATEXTENSIBLE cand = make_wave_extensible(mix_ch, requested_rate, k);
                        if (ep.client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &cand.Format, nullptr) == S_OK) {
                            chosen = cand;
                            found_fmt = true;
                            break;
                        }
                    }
                }
            }
        }
        if (!found_fmt) {
            ep.release();
            return Error(ErrorCode::NotSupported);
        }

        keel::discard(parse_wave_format(&chosen.Format, ep.format));

        REFERENCE_TIME def_rt = 0;
        REFERENCE_TIME min_rt = 0;
        keel::discard(ep.client->GetDevicePeriod(&def_rt, &min_rt));
        REFERENCE_TIME period_rt =
            static_cast<REFERENCE_TIME>((as<u64>(requested_frames) * kRefTimesPerSec) / as<u64>(requested_rate));
        if (period_rt < min_rt) period_rt = min_rt;

        hr = ep.client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period_rt, period_rt,
                                   &chosen.Format, nullptr);
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
            UINT32 aligned_frames = 0; // keel-lint: ignore
            hr = ep.client->GetBufferSize(&aligned_frames);
            if (SUCCEEDED(hr) && aligned_frames > 0) {
                ep.client->Release();
                ep.client = nullptr;
                hr = ep.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(&ep.client));
                if (SUCCEEDED(hr) && ep.client) {
                    period_rt = static_cast<REFERENCE_TIME>(
                        (as<u64>(aligned_frames) * kRefTimesPerSec + as<u64>(requested_rate) / 2ULL) /
                        as<u64>(requested_rate));
                    hr = ep.client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                               period_rt, period_rt, &chosen.Format, nullptr);
                }
            }
        }
        if (FAILED(hr)) {
            ep.release();
            return hresult_to_error(hr);
        }
        ep.period_frames =
            as<u32>((as<u64>(period_rt) * as<u64>(requested_rate) + kRefTimesPerSec - 1ULL) / kRefTimesPerSec);
    }

    UINT32 buf_frames = 0; // keel-lint: ignore
    hr = ep.client->GetBufferSize(&buf_frames);
    if (FAILED(hr) || buf_frames == 0) {
        ep.release();
        return hresult_to_error(hr);
    }
    ep.hw_buffer_frames = as<u32>(buf_frames);
    if (ep.period_frames == 0) ep.period_frames = ep.hw_buffer_frames;

    if (ep.event_driven) {
        ep.event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ep.event_handle) {
            ep.release();
            return Error(ErrorCode::IoError);
        }
        hr = ep.client->SetEventHandle(ep.event_handle);
        if (FAILED(hr)) {
            ep.release();
            return hresult_to_error(hr);
        }
    }

    if (flow == eRender) {
        hr = ep.client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&ep.render_client));
    } else {
        hr = ep.client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&ep.capture_client));
    }
    if (FAILED(hr)) {
        ep.release();
        return hresult_to_error(hr);
    }

    return Error::ok();
}

static Result<void*> wasapi_create_context(Allocator* alloc) {
    void* mem = alloc->try_alloc_bytes(sizeof(WasapiContext), alignof(WasapiContext));
    if (!mem) return Error(ErrorCode::Overflow);
    WasapiContext* ctx = new (mem) WasapiContext{};
    ctx->alloc = alloc;

    if (FAILED(ctx->com.hr)) {
        const HRESULT hr = ctx->com.hr;
        ctx->~WasapiContext();
        alloc->free_bytes(ctx, sizeof(WasapiContext), alignof(WasapiContext));
        return hresult_to_error(hr);
    }

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&ctx->enumerator));
    if (FAILED(hr) || !ctx->enumerator) {
        ctx->~WasapiContext();
        alloc->free_bytes(ctx, sizeof(WasapiContext), alignof(WasapiContext));
        return hresult_to_error(hr);
    }

    return static_cast<void*>(ctx);
}

static void wasapi_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    WasapiContext* ctx = static_cast<WasapiContext*>(raw_ctx);
    if (ctx->notifier) {
        ctx->notifier->detach();
    }
    if (ctx->enumerator) {
        if (ctx->notifier && ctx->notifier_registered) {
            ctx->enumerator->UnregisterEndpointNotificationCallback(ctx->notifier);
            ctx->notifier_registered = false;
        }
        ctx->enumerator->Release();
        ctx->enumerator = nullptr;
    }
    if (ctx->notifier) {
        ctx->notifier->~WasapiNotificationClient();
        alloc->free_bytes(ctx->notifier, sizeof(WasapiNotificationClient), alignof(WasapiNotificationClient));
        ctx->notifier = nullptr;
    }
    ctx->~WasapiContext();
    alloc->free_bytes(ctx, sizeof(WasapiContext), alignof(WasapiContext));
}

static Result<Array<DeviceInfo>> wasapi_enumerate_devices(void* raw_ctx, Allocator* alloc) {
    WasapiContext* ctx = static_cast<WasapiContext*>(raw_ctx);
    Array<DeviceInfo> out(alloc);

    const String def_out_id = get_default_endpoint_id(ctx->enumerator, eRender, alloc);
    const String def_in_id = get_default_endpoint_id(ctx->enumerator, eCapture, alloc);

    const EDataFlow flows[2] = {eRender, eCapture};
    for (u32 fi = 0; fi < 2; ++fi) {
        const EDataFlow flow = flows[fi];
        const StringRef def_id = (flow == eRender) ? def_out_id.as_ref() : def_in_id.as_ref();

        IMMDeviceCollection* coll = nullptr;
        HRESULT hr = ctx->enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll);
        if (FAILED(hr) || !coll) continue;

        UINT count = 0; // keel-lint: ignore
        if (SUCCEEDED(coll->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) { // keel-lint: ignore
                IMMDevice* dev = nullptr;
                if (SUCCEEDED(coll->Item(i, &dev)) && dev) {
                    DeviceInfo info;
                    if (populate_wasapi_device(dev, flow, def_id, alloc, info)) {
                        out.push_back(move(info));
                    }
                    dev->Release();
                }
            }
        }
        coll->Release();
    }

    return out;
}

static Error wasapi_set_device_change_callback(void* raw_ctx, DeviceChangeCallback cb) {
    WasapiContext* ctx = static_cast<WasapiContext*>(raw_ctx);
    {
        LockGuard<Mutex> lock(ctx->cb_mutex);
        ctx->change_cb = move(cb);
    }
    if (!ctx->notifier) {
        void* mem = ctx->alloc->try_alloc_bytes(sizeof(WasapiNotificationClient), alignof(WasapiNotificationClient));
        if (!mem) return Error(ErrorCode::Overflow);
        ctx->notifier = new (mem) WasapiNotificationClient(ctx);
        HRESULT hr = ctx->enumerator->RegisterEndpointNotificationCallback(ctx->notifier);
        if (FAILED(hr)) {
            ctx->notifier->~WasapiNotificationClient();
            ctx->alloc->free_bytes(ctx->notifier, sizeof(WasapiNotificationClient), alignof(WasapiNotificationClient));
            ctx->notifier = nullptr;
            return hresult_to_error(hr);
        }
        ctx->notifier_registered = true;
    }
    return Error::ok();
}

static Result<void*> wasapi_open_stream(void* raw_ctx, StreamRuntime* rt, const StreamConfig& cfg) {
    WasapiContext* ctx = static_cast<WasapiContext*>(raw_ctx);
    Allocator* alloc = rt->alloc;

    void* mem = alloc->try_alloc_bytes(sizeof(WasapiStream), alignof(WasapiStream));
    if (!mem) return Error(ErrorCode::Overflow);
    WasapiStream* s = new (mem) WasapiStream{};
    s->alloc = alloc;
    s->rt = rt;

    u32 max_hw = cfg.buffer_frames;

    if (cfg.output.channels > 0) {
        Error err = open_wasapi_endpoint(ctx->enumerator, eRender, cfg.output, cfg.sample_rate, cfg.buffer_frames,
                                         cfg.share_mode, cfg.minimize_latency, alloc, s->out_ep);
        if (err.is_err()) {
            s->~WasapiStream();
            alloc->free_bytes(s, sizeof(WasapiStream), alignof(WasapiStream));
            return err;
        }
        max_hw = max(max_hw, s->out_ep.hw_buffer_frames);
        rt->output_latency_frames.store(s->out_ep.hw_buffer_frames, MemoryOrder::Relaxed);
    }

    if (cfg.input.channels > 0) {
        Error err = open_wasapi_endpoint(ctx->enumerator, eCapture, cfg.input, cfg.sample_rate, cfg.buffer_frames,
                                         cfg.share_mode, cfg.minimize_latency, alloc, s->in_ep);
        if (err.is_err()) {
            s->out_ep.release();
            s->~WasapiStream();
            alloc->free_bytes(s, sizeof(WasapiStream), alignof(WasapiStream));
            return err;
        }
        max_hw = max(max_hw, s->in_ep.hw_buffer_frames);
        rt->input_latency_frames.store(s->in_ep.hw_buffer_frames, MemoryOrder::Relaxed);
    }

    if (!cfg.fixed_block_size) {
        if (cfg.output.channels > 0 && s->out_ep.period_frames > 0) {
            rt->buffer_frames = s->out_ep.period_frames;
        } else if (cfg.input.channels > 0 && s->in_ep.period_frames > 0) {
            rt->buffer_frames = s->in_ep.period_frames;
        }
    }

    if (!rt->prepare_buffers(max_hw)) {
        s->out_ep.release();
        s->in_ep.release();
        s->~WasapiStream();
        alloc->free_bytes(s, sizeof(WasapiStream), alignof(WasapiStream));
        return Error(ErrorCode::Overflow);
    }

    bool ok = true;
    if (cfg.output.channels > 0) {
        ok = ok && s->render_planar.init(cfg.output.channels, max_hw, alloc);
    }
    if (cfg.input.channels > 0) {
        ok = ok && s->capture_planar.init(cfg.input.channels, max_hw, alloc);
    }
    if (cfg.input.channels > 0 && cfg.output.channels > 0) {
        ok = ok && s->duplex_in_planar.init(cfg.input.channels, max_hw, alloc);
        auto rb_res = AudioRingBuffer::create(cfg.input.channels, max(max_hw * 8u, cfg.buffer_frames * 8u), alloc);
        if (rb_res.is_ok()) {
            s->duplex_ring = move(rb_res.value());
        } else {
            ok = false;
        }
    }

    if (!ok) {
        s->out_ep.release();
        s->in_ep.release();
        s->~WasapiStream();
        alloc->free_bytes(s, sizeof(WasapiStream), alignof(WasapiStream));
        return Error(ErrorCode::Overflow);
    }

    return static_cast<void*>(s);
}

static void wasapi_capture_loop(WasapiStream* s, bool duplex) noexcept {
    ComScope com;
    MmcssScope mmcss(s->rt->minimize_latency);

    auto& ep = s->in_ep;
    while (!s->stop_flag.load(MemoryOrder::Acquire)) {
        if (ep.event_driven && ep.event_handle) {
            const DWORD wr = WaitForSingleObject(ep.event_handle, 50); // keel-lint: ignore
            if (wr == WAIT_FAILED) break;
        } else {
            sleep_ms(2);
        }
        if (s->stop_flag.load(MemoryOrder::Acquire)) break;

        for (;;) {
            UINT32 packet_frames = 0; // keel-lint: ignore
            HRESULT hr = ep.capture_client->GetNextPacketSize(&packet_frames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                s->stop_flag.store(true, MemoryOrder::Release);
                s->rt->notify_error(hresult_to_error(hr), StreamStatus::DeviceLost);
                return;
            }
            if (FAILED(hr) || packet_frames == 0) break;

            BYTE* data = nullptr;
            UINT32 num_frames = 0; // keel-lint: ignore
            DWORD flags = 0;       // keel-lint: ignore
            hr = ep.capture_client->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                s->stop_flag.store(true, MemoryOrder::Release);
                s->rt->notify_error(hresult_to_error(hr), StreamStatus::DeviceLost);
                return;
            }
            if (FAILED(hr)) break;

            StreamStatus status = StreamStatus::None;
            if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0) {
                status |= StreamStatus::InputOverflow;
            }

            const u32 frames = min(as<u32>(num_frames), s->capture_planar.capacity_frames);
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                for (u32 c = 0; c < ep.user_channels; ++c) {
                    mem_zero(s->capture_planar.planes[c], as<usize>(frames) * sizeof(f32));
                }
            } else {
                deinterleave_wasapi_to_planar(data, ep.format, ep.first_channel, ep.user_channels, frames,
                                              s->capture_planar.planes);
            }

            ep.capture_client->ReleaseBuffer(num_frames);

            if (duplex) {
                StaticArray<ArrayRef<f32>, kMaxChannels> cap_slices{};
                for (u32 c = 0; c < ep.user_channels; ++c) {
                    cap_slices[c] = ArrayRef<f32>(s->capture_planar.planes[c], frames);
                }
                const u32 written = s->duplex_ring.write_planar(
                    ArrayRef<ArrayRef<f32>>(cap_slices.data(), ep.user_channels), frames);
                if (written < frames) {
                    s->rt->input_overflows.fetch_add(1, MemoryOrder::Relaxed);
                    s->rt->clock_drifts.fetch_add(1, MemoryOrder::Relaxed);
                }
            } else {
                const CallbackResult res = s->rt->process_hardware_f32_planar(
                    s->capture_planar.planes, nullptr, frames, status, monotonic_ns());
                if (res != CallbackResult::Continue) {
                    s->stop_flag.store(true, MemoryOrder::Release);
                    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
                    return;
                }
            }
        }
    }
}

static void wasapi_render_loop(WasapiStream* s, bool duplex) noexcept {
    ComScope com;
    MmcssScope mmcss(s->rt->minimize_latency);

    auto& ep = s->out_ep;
    const bool exclusive = (s->rt->share_mode == ShareMode::Exclusive);

    while (!s->stop_flag.load(MemoryOrder::Acquire)) {
        if (ep.event_handle) {
            const DWORD wr = WaitForSingleObject(ep.event_handle, 50); // keel-lint: ignore
            if (wr == WAIT_FAILED) break;
        }
        if (s->stop_flag.load(MemoryOrder::Acquire)) break;

        u32 frames_to_write = 0;
        if (exclusive) {
            frames_to_write = ep.hw_buffer_frames;
        } else {
            UINT32 padding = 0; // keel-lint: ignore
            HRESULT hr = ep.client->GetCurrentPadding(&padding);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                s->stop_flag.store(true, MemoryOrder::Release);
                s->rt->notify_error(hresult_to_error(hr), StreamStatus::DeviceLost);
                return;
            }
            if (FAILED(hr)) continue;
            if (as<u32>(padding) >= ep.hw_buffer_frames) continue;
            frames_to_write = ep.hw_buffer_frames - as<u32>(padding);
        }

        if (frames_to_write == 0) continue;
        frames_to_write = min(frames_to_write, s->render_planar.capacity_frames);

        BYTE* data = nullptr;
        HRESULT hr = ep.render_client->GetBuffer(static_cast<UINT32>(frames_to_write), &data); // keel-lint: ignore
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            s->stop_flag.store(true, MemoryOrder::Release);
            s->rt->notify_error(hresult_to_error(hr), StreamStatus::DeviceLost);
            return;
        }
        if (FAILED(hr) || !data) continue;

        StreamStatus status = StreamStatus::None;
        const f32* const* in_ptrs = nullptr;
        if (duplex) {
            if (!s->duplex_primed.load(MemoryOrder::Acquire)) {
                if (s->duplex_ring.available_read() >= frames_to_write) {
                    s->duplex_primed.store(true, MemoryOrder::Release);
                } else {
                    status |= StreamStatus::Priming;
                    for (u32 c = 0; c < s->rt->input_channels; ++c) {
                        mem_zero(s->duplex_in_planar.planes[c], as<usize>(frames_to_write) * sizeof(f32));
                    }
                    in_ptrs = s->duplex_in_planar.planes;
                }
            }
            if (s->duplex_primed.load(MemoryOrder::Acquire)) {
                StaticArray<MutArrayRef<f32>, kMaxChannels> in_slices{};
                for (u32 c = 0; c < s->rt->input_channels; ++c) {
                    in_slices[c] = MutArrayRef<f32>(s->duplex_in_planar.planes[c], frames_to_write);
                }
                const u32 got = s->duplex_ring.read_planar(
                    frames_to_write, ArrayRef<MutArrayRef<f32>>(in_slices.data(), s->rt->input_channels));
                if (got < frames_to_write) {
                    status |= StreamStatus::ClockDrift;
                    for (u32 c = 0; c < s->rt->input_channels; ++c) {
                        mem_zero(s->duplex_in_planar.planes[c] + got, as<usize>(frames_to_write - got) * sizeof(f32));
                    }
                }
                in_ptrs = s->duplex_in_planar.planes;
            }
        }

        const CallbackResult res = s->rt->process_hardware_f32_planar(
            in_ptrs, s->render_planar.planes, frames_to_write, status, monotonic_ns());

        interleave_planar_to_wasapi(s->render_planar.planes, ep.first_channel, ep.user_channels, frames_to_write, data,
                                    ep.format);
        ep.render_client->ReleaseBuffer(static_cast<UINT32>(frames_to_write), 0); // keel-lint: ignore

        if (res != CallbackResult::Continue) {
            s->stop_flag.store(true, MemoryOrder::Release);
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return;
        }
    }
}

static Error wasapi_start_stream(void* raw_stream) {
    WasapiStream* s = static_cast<WasapiStream*>(raw_stream);
    s->rt->reset_rt_state();
    s->duplex_ring.clear();
    s->duplex_primed.store(false, MemoryOrder::Release);
    s->stop_flag.store(false, MemoryOrder::Release);

    const bool has_out = (s->out_ep.client != nullptr);
    const bool has_in = (s->in_ep.client != nullptr);
    const bool duplex = has_out && has_in;

    // Pre-fill initial render buffer with silence so event-driven Start() triggers cleanly.
    if (has_out) {
        keel::discard(s->out_ep.client->Reset());
        BYTE* init_buf = nullptr;
        if (SUCCEEDED(s->out_ep.render_client->GetBuffer(static_cast<UINT32>(s->out_ep.hw_buffer_frames), // keel-lint: ignore
                                                         &init_buf)) &&
            init_buf) {
            mem_zero(init_buf, as<usize>(s->out_ep.hw_buffer_frames) * as<usize>(s->out_ep.format.frame_bytes));
            s->out_ep.render_client->ReleaseBuffer(static_cast<UINT32>(s->out_ep.hw_buffer_frames), // keel-lint: ignore
                                                   AUDCLNT_BUFFERFLAGS_SILENT);
        }
    }
    if (has_in) {
        keel::discard(s->in_ep.client->Reset());
    }

    s->rt->state.store(StreamState::Running, MemoryOrder::Release);

    if (has_in) {
        HRESULT hr = s->in_ep.client->Start();
        if (FAILED(hr)) {
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return hresult_to_error(hr);
        }
        auto th = Thread::spawn([s, duplex]() { wasapi_capture_loop(s, duplex); }, "keel_wasapi_in", s->alloc);
        if (th.is_err()) {
            keel::discard(s->in_ep.client->Stop());
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return th.error();
        }
        s->capture_thread = move(th.value());
    }

    if (has_out) {
        HRESULT hr = s->out_ep.client->Start();
        if (FAILED(hr)) {
            s->stop_flag.store(true, MemoryOrder::Release);
            if (s->capture_thread.joinable()) s->capture_thread.join();
            if (has_in) keel::discard(s->in_ep.client->Stop());
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return hresult_to_error(hr);
        }
        auto th = Thread::spawn([s, duplex]() { wasapi_render_loop(s, duplex); }, "keel_wasapi_out", s->alloc);
        if (th.is_err()) {
            s->stop_flag.store(true, MemoryOrder::Release);
            keel::discard(s->out_ep.client->Stop());
            if (s->capture_thread.joinable()) s->capture_thread.join();
            if (has_in) keel::discard(s->in_ep.client->Stop());
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return th.error();
        }
        s->render_thread = move(th.value());
    }

    return Error::ok();
}

static Error wasapi_stop_stream(void* raw_stream) {
    WasapiStream* s = static_cast<WasapiStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    s->stop_flag.store(true, MemoryOrder::Release);

    if (s->out_ep.event_handle) SetEvent(s->out_ep.event_handle);
    if (s->in_ep.event_handle) SetEvent(s->in_ep.event_handle);

    if (s->render_thread.joinable()) s->render_thread.join();
    if (s->capture_thread.joinable()) s->capture_thread.join();

    if (s->out_ep.client) keel::discard(s->out_ep.client->Stop());
    if (s->in_ep.client) keel::discard(s->in_ep.client->Stop());

    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

static void wasapi_close_stream(void* raw_stream, Allocator* alloc) {
    if (!raw_stream) return;
    WasapiStream* s = static_cast<WasapiStream*>(raw_stream);
    keel::discard(wasapi_stop_stream(s));
    s->out_ep.release();
    s->in_ep.release();
    s->~WasapiStream();
    alloc->free_bytes(s, sizeof(WasapiStream), alignof(WasapiStream));
}

static constexpr BackendOps kWasapiBackendOps = {
    Backend::Wasapi,
    &wasapi_create_context,
    &wasapi_destroy_context,
    &wasapi_enumerate_devices,
    &wasapi_set_device_change_callback,
    nullptr,
    &wasapi_open_stream,
    &wasapi_start_stream,
    &wasapi_stop_stream,
    &wasapi_stop_stream,
    &wasapi_close_stream,
    nullptr,
};

} // namespace

const BackendOps* get_wasapi_backend() noexcept { return &kWasapiBackendOps; }

} // namespace keel::audiodevice::detail

#endif // KEEL_AUDIODEVICE_HAS_WASAPI
