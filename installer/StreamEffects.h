#pragma once

#include <atlbase.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <cstdio>
#include <format>
#include <memory>
#include <string>
#include "../src/AecDiagnostics.h"

namespace StreamEffects
{
    struct Effects
    {
        bool hasAec = false;
        bool hasNoiseSuppression = false;
        bool aec = false;
        bool noiseSuppression = false;
    };

    inline HRESULT Query(IAudioClient *client, Effects &effects)
    {
        CComPtr<IAudioEffectsManager> manager;
        HRESULT hr = client->GetService(IID_PPV_ARGS(&manager));
        if (FAILED(hr)) return hr;

        AUDIO_EFFECT *list = nullptr;
        UINT32 count = 0;
        hr = manager->GetAudioEffects(&list, &count);
        if (SUCCEEDED(hr))
        {
            for (UINT32 i = 0; i < count; ++i)
            {
                const bool on = list[i].state == AUDIO_EFFECT_STATE_ON;
                if (list[i].id == AUDIO_EFFECT_TYPE_ACOUSTIC_ECHO_CANCELLATION)
                {
                    effects.hasAec = true;
                    effects.aec |= on;
                }
                if (list[i].id == AUDIO_EFFECT_TYPE_NOISE_SUPPRESSION)
                {
                    effects.hasNoiseSuppression = true;
                    effects.noiseSuppression |= on;
                }
            }
        }
        CoTaskMemFree(list);
        return hr;
    }

    struct Mode { PCWSTR name; GUID id; };
    inline const Mode kModes[] = {
        {L"Communications", AUDIO_SIGNALPROCESSINGMODE_COMMUNICATIONS},
        {L"Default", AUDIO_SIGNALPROCESSINGMODE_DEFAULT},
        {L"Speech", AUDIO_SIGNALPROCESSINGMODE_SPEECH},
    };

    struct StreamReport
    {
        std::wstring text;
        std::wstring renderId;
    };

    inline StreamReport ReadReport(PCWSTR endpoint, const Mode &mode)
    {
        wchar_t name[384];
        if (wcslen(endpoint) >= 256) return {};
        AecMappingName(endpoint, mode.id, name);
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!mapping) return {};
        std::unique_ptr<const AecCounters, decltype(&UnmapViewOfFile)> stats(
            static_cast<const AecCounters *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(AecCounters))),
            UnmapViewOfFile);
        CloseHandle(mapping);
        if (!stats || !stats->ready.load(std::memory_order_acquire)) return {};

        StreamReport report;
        const auto captures = stats->captureFrames.load();
        report.text = std::format(L"{}    Capture: {} Hz, {} frames\n", mode.name, stats->captureRate, captures);
        if (captures)
        {
            const auto applied = stats->applied.Load();
            const auto mix = [](bool enabled, int percent) -> std::wstring
            {
                return enabled ? std::format(L"{}%", percent) : L"Off";
            };
            const auto voice = applied.voiceEnhancer
                ? std::format(L"{:+.1f} dB gain, {} dBFS threshold", applied.gainHalfDb * 0.5, applied.thresholdDb)
                : L"Off";
            report.text += std::format(L"AEC3: {}    RNNoise: {}    Voice: {}\n",
                mix(applied.echoCancellation != 0, applied.echoMix),
                mix(applied.noiseSuppression != 0, applied.noiseMix), voice);
            if (applied.voiceEnhancer)
            {
                report.text += std::format(L"Tone (dB): warmth {:+.1f}, low mids {:+.1f}, presence {:+.1f}, air {}    De-ess: {}\n",
                    applied.warmth / 10.0, applied.lowMids / 10.0, applied.presence / 10.0,
                    stats->captureRate >= 32000 ? std::format(L"{:+.1f}", applied.air / 10.0) : L"N/A",
                    stats->captureRate >= 16000 ? std::format(L"{} dBFS", applied.deEssThresholdDb) : L"N/A");
            }
            const auto noise = stats->noise.load();
            report.text += std::format(L"Speech probability: {}%    Adaptive: {}    Current mix: {}%    Reduction: {} dB\n",
                noise.speechPercent, noise.adaptive ? L"On" : L"Off", noise.mixPercent, noise.reductionDb);
        }
        else report.text += L"Waiting for the first capture frame.\n";

        if (stats->hasReference)
        {
            report.renderId.assign(stats->renderId, wcsnlen_s(stats->renderId, ARRAYSIZE(stats->renderId)));
            const auto inputs = stats->acceptCalls.load();
            report.text += std::format(L"Reference: {} Hz, {} render frames, {} input calls\n",
                stats->renderRate, stats->renderFrames.load(), inputs);
            if (!inputs) report.text += L"No loopback packets yet. Check playback on the reference device.\n";
            const auto matched = stats->matched.load();
            const auto missing = stats->missing.load();
            const auto outOfWindow = stats->outOfWindow.load();
            // Matching happens before captureFrames advances. Use the lookup outcomes
            // as the denominator so a poll between the two never reports over 100%.
            const auto lookups = matched + missing + outOfWindow;
            report.text += std::format(L"Matched: {} ({})    Missing: {}    Out of window: {}\n",
                matched, lookups ? std::format(L"{:.1f}%", 100.0 * matched / lookups) : L"N/A", missing, outOfWindow);
        }
        else report.text += L"Reference: no playback input connected.\n";

        report.text += std::format(L"Discontinuities: {}    Overflows: {}    Underruns: {}\n",
            stats->discontinuities.load(), stats->overflows.load(), stats->underruns.load());
        const auto callbacks = stats->callbacks.load();
        if (callbacks)
        {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            const double us = 1.0e6 / static_cast<double>(frequency.QuadPart);
            report.text += std::format(L"APOProcess: {} calls    Mean: {:.1f} us    Worst: {:.1f} us",
                callbacks, us * stats->totalTicks.load() / callbacks, us * stats->worstTicks.load());
        }
        else report.text += L"Waiting for the first audio callback.";
        return report;
    }

    inline bool PrintCounters(PCWSTR endpoint)
    {
        bool found = false;
        for (const Mode &mode : kModes)
        {
            const auto report = ReadReport(endpoint, mode);
            if (report.text.empty()) continue;
            found = true;
            wprintf(L"  Aec3Apo %s\n", report.text.c_str());
            if (!report.renderId.empty()) wprintf(L"  Playback device: %s\n", report.renderId.c_str());
        }
        return found;
    }

    // Open a real communications stream without saving any microphone data.
    inline HRESULT Probe(IMMDevice *device, Effects &effects, bool verbose)
    {
        CComPtr<IAudioClient2> client;
        HRESULT hr = device->Activate(__uuidof(IAudioClient2), CLSCTX_INPROC_SERVER, nullptr,
                                      reinterpret_cast<void **>(&client));
        if (FAILED(hr)) return hr;
        AudioClientProperties properties{};
        properties.cbSize = sizeof(properties);
        properties.eCategory = AudioCategory_Communications;
        hr = client->SetClientProperties(&properties);
        if (FAILED(hr)) return hr;
        CComHeapPtr<WAVEFORMATEX> format;
        hr = client->GetMixFormat(&format);
        if (FAILED(hr)) return hr;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 0, 0, format, nullptr);
        if (FAILED(hr)) return hr;
        if (verbose)
        {
            wprintf(L"  Communications stream %lu Hz, %u channel(s)\n", format->nSamplesPerSec, format->nChannels);
            hr = client->Start();
            if (FAILED(hr)) return hr;
            Sleep(1500);
        }
        hr = Query(client, effects);
        if (verbose)
        {
            if (SUCCEEDED(hr))
            {
                wprintf(L"  Windows reports AEC %s, noise suppression %s (all providers)\n",
                        !effects.hasAec ? L"not reported" : effects.aec ? L"on" : L"off",
                        !effects.hasNoiseSuppression ? L"not reported" : effects.noiseSuppression ? L"on" : L"off");
            }
            CComHeapPtr<wchar_t> id;
            if (FAILED(device->GetId(&id)) || !PrintCounters(id))
            {
                wprintf(L"  No Aec3Apo counters visible. Enable Stream diagnostics in More settings and keep the window open.\n");
            }
            client->Stop();
        }
        return hr;
    }
}
