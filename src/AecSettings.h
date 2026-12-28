#pragma once

#include <atlbase.h>
#include <mmdeviceapi.h>
#include <propvarutil.h>
#include <atomic>
#include <cstdint>

namespace AecSettings
{
    // Keep these in sync with the MFX context and defaults in aec3apo_component.inf.
    inline constexpr GUID kContext = {0xf519375e, 0xa437, 0x47a7, {0x8d, 0x47, 0x66, 0xd1, 0xc5, 0xa3, 0x8a, 0x73}};
    inline constexpr GUID kFormat = {0x2ed8dc96, 0xf805, 0x4afa, {0xb5, 0xca, 0xb4, 0xa9, 0x26, 0x9d, 0xe4, 0x82}};

    // One lock-free snapshot per capture frame. Signed dB settings use signed DWORDs in CAPX.
    struct Values
    {
        int8_t voiceEnhancer = 1;
        int8_t echoCancellation = 1;
        int8_t noiseSuppression = 1;
        int8_t echoMix = 100;
        int8_t noiseMix = 100;
        int8_t gainHalfDb = 3;
        int8_t thresholdDb = -18;
        int8_t diagnostics = 0;

        int EchoPercent() const { return echoCancellation ? echoMix : 0; }
        int NoisePercent() const { return noiseSuppression ? noiseMix : 0; }
    };
    static_assert(std::atomic<Values>::is_always_lock_free);

    struct Setting
    {
        PROPERTYKEY key;
        int8_t Values::*field;
        int minimum;
        int maximum;
    };

    inline constexpr Setting kVoiceEnhancer{{kFormat, 3}, &Values::voiceEnhancer, 0, 1};
    inline constexpr Setting kEchoCancellation{{kFormat, 4}, &Values::echoCancellation, 0, 1};
    inline constexpr Setting kNoiseSuppression{{kFormat, 5}, &Values::noiseSuppression, 0, 1};
    inline constexpr Setting kEchoMix{{kFormat, 6}, &Values::echoMix, 0, 100};
    inline constexpr Setting kNoiseMix{{kFormat, 7}, &Values::noiseMix, 0, 100};
    inline constexpr Setting kGain{{kFormat, 8}, &Values::gainHalfDb, -24, 24};
    inline constexpr Setting kThreshold{{kFormat, 9}, &Values::thresholdDb, -36, -6};
    // The settings dialog clears this override when it closes.
    inline constexpr Setting kDiagnostics{{kFormat, 10}, &Values::diagnostics, 0, 1};
    inline constexpr Setting kSettings[] = {kVoiceEnhancer, kEchoCancellation, kNoiseSuppression,
                                            kEchoMix, kNoiseMix, kGain, kThreshold, kDiagnostics};

    inline HRESULT Open(IMMDevice *device, IAudioSystemEffectsPropertyStore **effects)
    {
        PROPVARIANT context{};
        HRESULT hr = InitPropVariantFromCLSID(kContext, &context);
        if (FAILED(hr)) return hr;
        hr = device->Activate(__uuidof(IAudioSystemEffectsPropertyStore), CLSCTX_INPROC_SERVER,
                              &context, reinterpret_cast<void **>(effects));
        PropVariantClear(&context);
        return hr;
    }

    inline HRESULT Read(IPropertyStore *store, const Setting &setting, const Values &defaults, Values &values)
    {
        PROPVARIANT value{};
        HRESULT hr = store->GetValue(setting.key, &value);
        if (SUCCEEDED(hr))
        {
            if (value.vt == VT_EMPTY) values.*setting.field = defaults.*setting.field;
            else if (value.vt == VT_UI4)
            {
                const auto number = static_cast<LONG>(value.ulVal);
                if (number >= setting.minimum && number <= setting.maximum)
                    values.*setting.field = static_cast<int8_t>(number);
                else hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
            else hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        PropVariantClear(&value);
        return hr;
    }

    inline HRESULT Load(IAudioSystemEffectsPropertyStore *effects, Values &defaults, Values &values)
    {
        CComPtr<IPropertyStore> store;
        if (SUCCEEDED(effects->OpenDefaultPropertyStore(STGM_READ, &store)))
        {
            for (const auto &setting : kSettings) Read(store, setting, Values{}, defaults);
        }
        values = defaults;
        CComPtr<IPropertyStore> user;
        HRESULT hr = effects->OpenUserPropertyStore(STGM_READ, &user);
        if (FAILED(hr)) return hr;
        for (const auto &setting : kSettings)
        {
            const HRESULT result = Read(user, setting, defaults, values);
            if (FAILED(result)) hr = result;
        }
        return hr;
    }
}
