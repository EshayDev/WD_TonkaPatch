// Digital-output compatibility adapted from WD-Proper-Audio-Fix
// (MIT, copyright 2026 JG7834). https://github.com/JG7834/WD-Proper-Audio-Fix
#include "early/digital_audio.hpp"

#include <cstddef>
#include <cstring>
#include <cwctype>

#include <algorithm>
#include <array>
#include <atomic>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <wrl/client.h>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>

#include "logger.hpp"

#include "early/audio_format.hpp"
#include "early/early.hpp"

namespace early::digital_audio {
    namespace {
        using Microsoft::WRL::ComPtr;
        constexpr PROPERTYKEY device_format {
            {0xF19F064D, 0x082C, 0x4E27, {0xBC, 0x73, 0x68, 0x82, 0xA1, 0xBB, 0x8E, 0x4C}}, 0};
        constexpr PROPERTYKEY oem_format {
            {0xE4870E26, 0x3CC5, 0x4CD2, {0xBA, 0x46, 0xCA, 0x0A, 0x9A, 0x70, 0xED, 0x04}}, 3};
        constexpr GUID endpoint_key {
            0x1DA5D803, 0xD492, 0x4EDD, {0x8C, 0x23, 0xE0, 0xC0, 0xFF, 0xEE, 0x7F, 0x0E}};
        constexpr PROPERTYKEY form_factor {endpoint_key, 0};
        constexpr PROPERTYKEY physical_speakers {endpoint_key, 3};
        constexpr PROPERTYKEY full_range_speakers {endpoint_key, 6};
        constexpr PROPERTYKEY friendly_name {
            {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};

        struct Endpoint {
            bool                 digital = false;
            WAVEFORMATEXTENSIBLE mix     = audio_format::make(2, 48000, 3, true);
            void                *owner   = nullptr;
        };

        safetyhook::InlineHook                g_activate, g_open_store, g_get_value;
        safetyhook::InlineHook                g_mix, g_support, g_initialize, g_properties;
        std::array<safetyhook::InlineHook, 4> g_release;
        std::mutex                            g_setup_mutex, g_state_mutex;
        std::unordered_map<void *, Endpoint>  g_clients, g_stores;
        std::atomic<bool>                     g_ready {false};
        thread_local bool                     g_internal = false;

        struct InternalScope {
            bool previous = std::exchange(g_internal, true);
            ~InternalScope() { g_internal = previous; }
        };

        auto same_key(REFPROPERTYKEY a, REFPROPERTYKEY b) -> bool {
            return a.pid == b.pid && IsEqualGUID(a.fmtid, b.fmtid);
        }

        auto vslot(void *object, int index) -> void * {
            return (*static_cast<void ***>(object))[index];
        }

        auto arm(safetyhook::InlineHook &slot, void *object, int index, void *callback) -> bool {
            auto result = safetyhook::InlineHook::create(vslot(object, index),
                                                         callback,
                                                         safetyhook::InlineHook::StartDisabled);
            if (!result) {
                return false;
            }
            slot = std::move(*result);
            return static_cast<bool>(slot.enable());
        }

        auto context(const std::unordered_map<void *, Endpoint> &map, void *object) -> Endpoint {
            std::scoped_lock lock(g_state_mutex);
            const auto       it = map.find(object);
            return it != map.end() ? it->second : Endpoint {};
        }

        template<std::size_t Index>
        auto STDMETHODCALLTYPE release_object(void *object) -> ULONG {
            const auto entry      = context(g_clients, object);
            const auto owner      = entry.owner != nullptr ? entry.owner : object;
            const auto references = g_release[Index].unsafe_call<ULONG>(object);
            if (references == 0) {
                std::scoped_lock lock(g_state_mutex);
                std::erase_if(g_clients,
                              [&](const auto &item) { return item.second.owner == owner; });
                g_stores.erase(object);
            }
            return references;
        }

        auto arm_release(void *object) -> bool {
            void *target = vslot(object, 2);
            for (const auto &hook : g_release) {
                if (hook && hook.target() == target) {
                    return true;
                }
            }
            const std::array<void *, 4> callbacks {reinterpret_cast<void *>(&release_object<0>),
                                                   reinterpret_cast<void *>(&release_object<1>),
                                                   reinterpret_cast<void *>(&release_object<2>),
                                                   reinterpret_cast<void *>(&release_object<3>)};
            for (std::size_t i = 0; i < g_release.size(); ++i) {
                if (!g_release[i]) {
                    return arm(g_release[i], object, 2, callbacks[i]);
                }
            }
            return false;
        }

        // Inspect native properties/mix format, never our spoofed answers. The
        // render-flow check leaves microphone/capture endpoints alone.
        auto inspect(IMMDevice *device) -> Endpoint {
            InternalScope       scope;
            Endpoint            result;
            ComPtr<IMMEndpoint> endpoint;
            EDataFlow           flow = eAll;
            if (FAILED(device->QueryInterface(IID_PPV_ARGS(&endpoint))) ||
                FAILED(endpoint->GetDataFlow(&flow)) || flow != eRender) {
                return result;
            }
            ComPtr<IPropertyStore> store;
            if (FAILED(device->OpenPropertyStore(STGM_READ, &store))) {
                return result;
            }
            PROPVARIANT value {};
            if (SUCCEEDED(store->GetValue(form_factor, &value)) && value.vt == VT_UI4) {
                result.digital = value.ulVal == SPDIF;
            }
            PropVariantClear(&value);
            if (SUCCEEDED(store->GetValue(friendly_name, &value)) && value.vt == VT_LPWSTR &&
                value.pwszVal != nullptr) {
                std::wstring name(value.pwszVal);
                std::ranges::transform(name, name.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                result.digital |= name.find(L"digital output") != std::wstring::npos ||
                                  name.find(L"s/pdif") != std::wstring::npos ||
                                  name.find(L"spdif") != std::wstring::npos;
            }
            PropVariantClear(&value);
            if (SUCCEEDED(store->GetValue(device_format, &value)) && value.vt == VT_BLOB &&
                value.blob.pBlobData != nullptr && value.blob.cbSize >= sizeof(WAVEFORMATEX)) {
                const auto *format = reinterpret_cast<const WAVEFORMATEX *>(value.blob.pBlobData);
                if (format->wFormatTag == WAVE_FORMAT_DOLBY_AC3_SPDIF ||
                    (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                     value.blob.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) && format->cbSize >= 22 &&
                     !audio_format::linear(format))) {
                    result.digital = true;
                }
            }
            PropVariantClear(&value);
            if (!result.digital) {
                return result;
            }
            ComPtr<IAudioClient> client;
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient),
                                           CLSCTX_ALL,
                                           nullptr,
                                           reinterpret_cast<void **>(client.GetAddressOf())))) {
                WAVEFORMATEX *mix = nullptr;
                if (SUCCEEDED(client->GetMixFormat(&mix)) && audio_format::linear(mix)) {
                    DWORD mask = 0;
                    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) {
                        mask = reinterpret_cast<WAVEFORMATEXTENSIBLE *>(mix)->dwChannelMask;
                    }
                    result.mix =
                        audio_format::make(mix->nChannels, mix->nSamplesPerSec, mask, true);
                }
                CoTaskMemFree(mix);
            }
            return result;
        }

        auto STDMETHODCALLTYPE open_store(IMMDevice *self, DWORD access, IPropertyStore **out)
            -> HRESULT {
            const auto hr = g_open_store.unsafe_call<HRESULT>(self, access, out);
            if (!g_internal && g_ready.load(std::memory_order_acquire) && SUCCEEDED(hr) &&
                out != nullptr && *out != nullptr) {
                const auto       entry = inspect(self);
                std::scoped_lock lock(g_state_mutex);
                g_stores[*out] = entry;
            }
            return hr;
        }

        auto STDMETHODCALLTYPE get_value(IPropertyStore *self, REFPROPERTYKEY key, PROPVARIANT *out)
            -> HRESULT {
            const auto hr = g_get_value.unsafe_call<HRESULT>(self, &key, out);
            if (g_internal || FAILED(hr) || out == nullptr) {
                return hr;
            }
            const auto entry = context(g_stores, self);
            if (!entry.digital) {
                return hr;
            }
            if (same_key(key, device_format) || same_key(key, oem_format)) {
                auto *format = static_cast<WAVEFORMATEXTENSIBLE *>(
                    CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
                if (format != nullptr) {
                    *format = audio_format::make(entry.mix.Format.nChannels,
                                                 entry.mix.Format.nSamplesPerSec,
                                                 entry.mix.dwChannelMask,
                                                 false);
                    PropVariantClear(out);
                    out->vt             = VT_BLOB;
                    out->blob.cbSize    = sizeof(*format);
                    out->blob.pBlobData = reinterpret_cast<BYTE *>(format);
                    xaudio_state().digital_formats.fetch_add(1, std::memory_order_relaxed);
                }
            } else if ((same_key(key, physical_speakers) || same_key(key, full_range_speakers)) &&
                       (out->vt == VT_UI4 || out->vt == VT_EMPTY)) {
                out->vt    = VT_UI4;
                out->ulVal = entry.mix.dwChannelMask;
            }
            return hr;
        }

        auto STDMETHODCALLTYPE
            activate(IMMDevice *self, REFIID iid, DWORD flags, PROPVARIANT *parameters, void **out)
                -> HRESULT {
            const auto hr = g_activate.unsafe_call<HRESULT>(self, &iid, flags, parameters, out);
            if (g_internal || !g_ready.load(std::memory_order_acquire) || FAILED(hr) ||
                out == nullptr || *out == nullptr ||
                !(IsEqualIID(iid, __uuidof(IAudioClient)) ||
                  IsEqualIID(iid, __uuidof(IAudioClient2)) ||
                  IsEqualIID(iid, __uuidof(IAudioClient3)))) {
                return hr;
            }
            auto entry = inspect(self);
            // Record aliases as QueryInterface may return a different pointer
            // for IAudioClient2/3. Their final Release clears the whole family.
            auto            *unknown = static_cast<IUnknown *>(*out);
            ComPtr<IUnknown> owner;
            unknown->QueryInterface(IID_PPV_ARGS(&owner));
            entry.owner = owner != nullptr ? owner.Get() : unknown;
            std::array<ComPtr<IUnknown>, 3>  aliases;
            const std::array<const IID *, 3> ids {&__uuidof(IAudioClient),
                                                  &__uuidof(IAudioClient2),
                                                  &__uuidof(IAudioClient3)};
            for (std::size_t i = 0; i < ids.size(); ++i) {
                unknown->QueryInterface(*ids[i],
                                        reinterpret_cast<void **>(aliases[i].GetAddressOf()));
            }
            {
                std::scoped_lock lock(g_state_mutex);
                g_clients[*out] = entry;
                for (const auto &alias : aliases) {
                    if (alias != nullptr) {
                        g_clients[alias.Get()] = entry;
                    }
                }
            }
            if (entry.digital) {
                log::get()->info(
                    "DigitalAudio: digital render client, {}ch {} Hz; shared-mode conversion and driver effects enabled",
                    entry.mix.Format.nChannels,
                    entry.mix.Format.nSamplesPerSec);
            }
            return hr;
        }

        auto STDMETHODCALLTYPE get_mix(IAudioClient *self, WAVEFORMATEX **out) -> HRESULT {
            const auto hr    = g_mix.unsafe_call<HRESULT>(self, out);
            const auto entry = !g_internal ? context(g_clients, self) : Endpoint {};
            if (SUCCEEDED(hr) && out != nullptr && *out != nullptr && entry.digital) {
                auto *format = static_cast<WAVEFORMATEXTENSIBLE *>(
                    CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
                if (format != nullptr) {
                    *format = entry.mix;
                    CoTaskMemFree(*out);
                    *out = &format->Format;
                }
            }
            return hr;
        }

        auto STDMETHODCALLTYPE is_supported(IAudioClient       *self,
                                            AUDCLNT_SHAREMODE   mode,
                                            const WAVEFORMATEX *format,
                                            WAVEFORMATEX      **closest) -> HRESULT {
            auto hr = g_support.unsafe_call<HRESULT>(self, mode, format, closest);
            if (!g_internal && context(g_clients, self).digital &&
                mode == AUDCLNT_SHAREMODE_SHARED && audio_format::linear(format) &&
                (hr == S_FALSE || hr == AUDCLNT_E_UNSUPPORTED_FORMAT)) {
                if (closest != nullptr) {
                    CoTaskMemFree(*closest);
                    *closest = nullptr;
                }
                hr = S_OK;
            }
            return hr;
        }

        auto STDMETHODCALLTYPE initialize(IAudioClient       *self,
                                          AUDCLNT_SHAREMODE   mode,
                                          DWORD               flags,
                                          REFERENCE_TIME      duration,
                                          REFERENCE_TIME      period,
                                          const WAVEFORMATEX *format,
                                          LPCGUID             session) -> HRESULT {
            if (!g_internal && context(g_clients, self).digital &&
                mode == AUDCLNT_SHAREMODE_SHARED && audio_format::linear(format) &&
                (flags & AUDCLNT_STREAMFLAGS_LOOPBACK) == 0) {
                flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            }
            return g_initialize
                .unsafe_call<HRESULT>(self, mode, flags, duration, period, format, session);
        }

        auto STDMETHODCALLTYPE set_properties(IAudioClient2               *self,
                                              const AudioClientProperties *properties) -> HRESULT {
            if (!g_internal && context(g_clients, self).digital && properties != nullptr &&
                properties->cbSize >= offsetof(AudioClientProperties, Options) &&
                properties->cbSize <= sizeof(AudioClientProperties)) {
                AudioClientProperties adjusted {};
                std::memcpy(&adjusted, properties, properties->cbSize);
                adjusted.bIsOffload = FALSE;
                if (properties->cbSize == sizeof(AudioClientProperties)) {
                    adjusted.Options = static_cast<AUDCLNT_STREAMOPTIONS>(
                        adjusted.Options & ~AUDCLNT_STREAMOPTIONS_RAW);
                }
                return g_properties.unsafe_call<HRESULT>(self, &adjusted);
            }
            return g_properties.unsafe_call<HRESULT>(self, properties);
        }
    } // namespace

    void observe_enumerator(void *object) {
        if (!xaudio_state().options.digital || g_internal ||
            g_ready.load(std::memory_order_acquire)) {
            return;
        }
        std::scoped_lock lock(g_setup_mutex);
        if (g_ready.load(std::memory_order_relaxed)) {
            return;
        }
        InternalScope          scope;
        auto                  *enumerator = static_cast<IMMDeviceEnumerator *>(object);
        ComPtr<IMMDevice>      device;
        ComPtr<IPropertyStore> store;
        ComPtr<IAudioClient>   client;
        ComPtr<IAudioClient2>  client2;
        ComPtr<IAudioClient3>  client3;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
            FAILED(device->OpenPropertyStore(STGM_READ, &store)) ||
            FAILED(device->Activate(__uuidof(IAudioClient),
                                    CLSCTX_ALL,
                                    nullptr,
                                    reinterpret_cast<void **>(client.GetAddressOf())))) {
            return; // A later enumerator creation can retry if no endpoint exists yet.
        }
        client.As(&client2);
        client.As(&client3);
        const bool ready =
            arm_release(store.Get()) && arm_release(client.Get()) &&
            (client2 == nullptr || arm_release(client2.Get())) &&
            (client3 == nullptr || arm_release(client3.Get())) &&
            arm(g_get_value, store.Get(), 5, reinterpret_cast<void *>(&get_value)) &&
            arm(g_mix, client.Get(), 8, reinterpret_cast<void *>(&get_mix)) &&
            arm(g_support, client.Get(), 7, reinterpret_cast<void *>(&is_supported)) &&
            arm(g_initialize, client.Get(), 3, reinterpret_cast<void *>(&initialize)) &&
            (client2 == nullptr ||
             arm(g_properties, client2.Get(), 16, reinterpret_cast<void *>(&set_properties))) &&
            arm(g_open_store, device.Get(), 4, reinterpret_cast<void *>(&open_store)) &&
            arm(g_activate, device.Get(), 3, reinterpret_cast<void *>(&activate));
        if (!ready) {
            g_activate.reset();
            g_open_store.reset();
            g_properties.reset();
            g_initialize.reset();
            g_support.reset();
            g_mix.reset();
            g_get_value.reset();
            for (auto &hook : g_release) {
                hook.reset();
            }
            log::get()->warn(
                "DigitalAudio: WASAPI hooks unavailable; keeping native audio behavior");
            return;
        }
        g_ready.store(true, std::memory_order_release);
        xaudio_state().digital_armed.store(true, std::memory_order_release);
        log::get()->info("DigitalAudio: WASAPI compatibility armed for digital render endpoints");
    }
} // namespace early::digital_audio
