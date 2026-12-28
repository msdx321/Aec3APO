#pragma once

#include <atlbase.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <cstdio>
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

    inline const AecCounters *MapCounters(PCWSTR endpoint, REFGUID mode)
    {
        wchar_t name[384];
        if (wcslen(endpoint) >= 256) return nullptr;
        AecMappingName(endpoint, mode, name);
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!mapping) return nullptr;
        const auto *stats = static_cast<const AecCounters *>(
            MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(AecCounters)));
        CloseHandle(mapping);
        return stats;
    }

    inline bool PrintCounters(PCWSTR endpoint)
    {
        bool found = false;
        for (const Mode &mode : kModes)
        {
            const auto *stats = MapCounters(endpoint, mode.id);
            if (!stats) continue;
            if (stats->ready.load(std::memory_order_acquire))
            {
                found = true;
                LARGE_INTEGER frequency;
                QueryPerformanceFrequency(&frequency);
                const double us = 1.0e6 / static_cast<double>(frequency.QuadPart);
                const UINT64 captures = stats->captureFrames.load();
                const UINT64 matches = stats->matched.load();
                const UINT64 callbacks = stats->callbacks.load();
                wprintf(L"  Aec3Apo %s, %d Hz capture, auxiliary input %s (%d Hz) %.255s\n",
                        mode.name, stats->captureRate, stats->hasReference ? L"connected" : L"absent",
                        stats->renderRate, stats->renderId);
                wprintf(L"    AcceptInput %llu, render frames %llu, capture frames %llu, matched %llu (%.1f%%)\n"
                        L"    missing %llu, out of window %llu, discontinuities %llu, overflows %llu, underruns %llu\n",
                        stats->acceptCalls.load(), stats->renderFrames.load(), captures, matches,
                        captures ? 100.0 * matches / captures : 0.0, stats->missing.load(),
                        stats->outOfWindow.load(), stats->discontinuities.load(),
                        stats->overflows.load(), stats->underruns.load());
                wprintf(L"    APOProcess %llu calls, mean %.1f us, worst %.1f us\n", callbacks,
                        callbacks ? us * stats->totalTicks.load() / callbacks : 0.0, us * stats->worstTicks.load());
                if (stats->hasReference && !stats->acceptCalls.load())
                    wprintf(L"    No loopback packets yet. Check playback on the reference device.\n");
            }
            UnmapViewOfFile(stats);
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
                        effects.aec ? L"on" : L"off", effects.noiseSuppression ? L"on" : L"off");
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
