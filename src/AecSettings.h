#pragma once

#include <atlbase.h>
#include <mmdeviceapi.h>
#include <propvarutil.h>
#include <atomic>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace AecSettings
{
    // Keep these in sync with the MFX context and defaults in aec3apo_component.inf.
    inline constexpr GUID kContext = {0xf519375e, 0xa437, 0x47a7, {0x8d, 0x47, 0x66, 0xd1, 0xc5, 0xa3, 0x8a, 0x73}};
    inline constexpr GUID kFormat = {0x2ed8dc96, 0xf805, 0x4afa, {0xb5, 0xca, 0xb4, 0xa9, 0x26, 0x9d, 0xe4, 0x82}};

    // Signed dB settings use signed DWORDs in CAPX.
    // Declare every field here. Member pointers from separate base classes
    // aliased each other in the constexpr CAPX table on MSVC.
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

        int8_t adaptive = 0;
        int8_t speechThreshold = 50;
        int8_t speechProtection = 25;
        int8_t pauseReductionDb = 12;
        int8_t holdFrames = 20;
        int8_t fadeFrames = 15;
        int8_t reserved[2]{};

        // EQ gains are in tenths of a dB to preserve the original voicing.
        int8_t warmth = 18;
        int8_t lowMids = 0;
        int8_t presence = 8;
        int8_t air = 0;
        int8_t deEssThresholdDb = -24;
        int8_t voiceReserved[3]{};

        int EchoPercent() const { return echoCancellation ? echoMix : 0; }
        int NoisePercent() const { return noiseSuppression ? noiseMix : 0; }
        int SpeechMix() const { return (NoisePercent() * (100 - speechProtection) + 50) / 100; }
    };

    // CAPX notifies one property at a time. Keep each group independently
    // lock-free, including when the capture thread publishes diagnostics.
    class AtomicValues
    {
        struct Words { uint64_t effects, noise, voice; };
        static_assert(sizeof(Values) == sizeof(Words) && offsetof(Values, adaptive) == offsetof(Words, noise)
                      && offsetof(Values, warmth) == offsetof(Words, voice));
        static_assert(std::atomic<uint64_t>::is_always_lock_free);
        std::atomic<uint64_t> m_effects;
        std::atomic<uint64_t> m_noise;
        std::atomic<uint64_t> m_voice;

    public:
        AtomicValues() { Store(Values{}); }

        Values Load() const
        {
            return std::bit_cast<Values>(Words{m_effects.load(std::memory_order_relaxed),
                                               m_noise.load(std::memory_order_relaxed),
                                               m_voice.load(std::memory_order_relaxed)});
        }

        void Store(const Values &values)
        {
            const auto words = std::bit_cast<Words>(values);
            m_effects.store(words.effects, std::memory_order_relaxed);
            m_noise.store(words.noise, std::memory_order_relaxed);
            m_voice.store(words.voice, std::memory_order_relaxed);
        }
    };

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
    inline constexpr Setting kAdaptive{{kFormat, 11}, &Values::adaptive, 0, 1};
    inline constexpr Setting kSpeechThreshold{{kFormat, 12}, &Values::speechThreshold, 10, 95};
    inline constexpr Setting kSpeechProtection{{kFormat, 13}, &Values::speechProtection, 0, 100};
    inline constexpr Setting kPauseReduction{{kFormat, 14}, &Values::pauseReductionDb, 0, 48};
    inline constexpr Setting kHold{{kFormat, 15}, &Values::holdFrames, 0, 100};
    inline constexpr Setting kFade{{kFormat, 16}, &Values::fadeFrames, 1, 100};
    inline constexpr Setting kWarmth{{kFormat, 17}, &Values::warmth, -60, 60};
    inline constexpr Setting kLowMids{{kFormat, 18}, &Values::lowMids, -60, 60};
    inline constexpr Setting kPresence{{kFormat, 19}, &Values::presence, -60, 60};
    inline constexpr Setting kAir{{kFormat, 20}, &Values::air, -60, 60};
    inline constexpr Setting kDeEssThreshold{{kFormat, 21}, &Values::deEssThresholdDb, -42, -6};
    inline constexpr int kMaxPauseFrames = kHold.maximum + kFade.maximum;
    inline constexpr Setting kSettings[] = {kVoiceEnhancer, kEchoCancellation, kNoiseSuppression,
                                            kEchoMix, kNoiseMix, kGain, kThreshold, kDiagnostics,
                                            kAdaptive, kSpeechThreshold, kSpeechProtection,
                                            kPauseReduction, kHold, kFade, kWarmth, kLowMids,
                                            kPresence, kAir, kDeEssThreshold};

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

    inline HRESULT Read(IPropertyStore *store, const Setting &setting, const Values &defaults, Values &values,
                        std::optional<LONG> *stored = nullptr)
    {
        PROPVARIANT value{};
        HRESULT hr = store->GetValue(setting.key, &value);
        if (SUCCEEDED(hr))
        {
            if (value.vt == VT_EMPTY) values.*setting.field = defaults.*setting.field;
            else if (value.vt == VT_UI4)
            {
                const auto number = static_cast<LONG>(value.ulVal);
                if (stored) *stored = number;
                if (number >= setting.minimum && number <= setting.maximum)
                    values.*setting.field = static_cast<int8_t>(number);
                else hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
            else hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        PropVariantClear(&value);
        return hr;
    }

    using InvalidOverrides = std::bitset<kDeEssThreshold.key.pid + 1>;

    inline HRESULT Load(IAudioSystemEffectsPropertyStore *effects, Values &defaults, Values &values,
                        InvalidOverrides *invalid = nullptr)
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
        std::optional<LONG> stored[InvalidOverrides{}.size()]{};
        InvalidOverrides bad;
        for (const auto &setting : kSettings)
        {
            const auto id = setting.key.pid;
            const HRESULT result = Read(user, setting, defaults, values, &stored[id]);
            if (result == HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) bad.set(id);
            else if (FAILED(result)) hr = result;
        }

        // Affected builds wrote identical overrides to keys 3..8 and 11..16.
        // Require an out-of-range pair before discarding any in-range duplicates.
        constexpr auto offset = kAdaptive.key.pid - kVoiceEnhancer.key.pid;
        InvalidOverrides pairs;
        for (auto id = kVoiceEnhancer.key.pid; id <= kGain.key.pid; ++id)
        {
            if (stored[id] && stored[id] == stored[id + offset])
            {
                pairs.set(id);
                pairs.set(id + offset);
            }
        }
        if ((bad & pairs).any()) bad |= pairs;
        for (const auto &setting : kSettings)
            if (bad[setting.key.pid]) values.*setting.field = defaults.*setting.field;
        if (invalid) *invalid = bad;
        return hr;
    }
}
