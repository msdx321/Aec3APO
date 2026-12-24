// Compare communications processing and RAW capture at the same playback level.
// Report the actual Windows effects and clock skew for each run.

#include <windows.h>
#include <atlbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>

#include "../../installer/StreamEffects.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    constexpr int kSampleRateHz = 48000;
    constexpr REFERENCE_TIME kBufferDuration = 200000; // 20 ms
    constexpr float kPlaybackGain = 0.35f;
    constexpr double kWarmupSeconds = 4.0;

    bool ReadWavMono16(const std::wstring &path, std::vector<float> &samples)
    {
        std::ifstream file(path, std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        size_t offset = 12;
        while (offset + 8 <= data.size())
        {
            uint32_t size = 0;
            memcpy(&size, data.data() + offset + 4, sizeof(size));
            if (std::string(data.data() + offset, 4) == "data")
            {
                const size_t count = (std::min<size_t>)(size, data.size() - offset - 8) / sizeof(int16_t);
                samples.resize(count);
                for (size_t i = 0; i < count; ++i)
                {
                    int16_t value = 0;
                    memcpy(&value, data.data() + offset + 8 + (i * sizeof(int16_t)), sizeof(value));
                    samples[i] = static_cast<float>(value) / 32768.0f;
                }
                return true;
            }
            offset += 8 + size + (size & 1u);
        }
        return false;
    }

    bool WriteWavFloat(const std::wstring &path, const std::vector<float> &samples)
    {
        std::ofstream file(path, std::ios::binary);
        const uint32_t dataBytes = static_cast<uint32_t>(samples.size() * sizeof(float));
        const uint32_t riffBytes = 36 + dataBytes;
        const uint32_t fmtBytes = 16;
        const uint16_t format = 3;
        const uint16_t channels = 1;
        const uint32_t rate = kSampleRateHz;
        const uint32_t byteRate = rate * sizeof(float);
        const uint16_t blockAlign = sizeof(float);
        const uint16_t bits = 32;
        file.write("RIFF", 4);
        file.write(reinterpret_cast<const char *>(&riffBytes), 4);
        file.write("WAVEfmt ", 8);
        file.write(reinterpret_cast<const char *>(&fmtBytes), 4);
        file.write(reinterpret_cast<const char *>(&format), 2);
        file.write(reinterpret_cast<const char *>(&channels), 2);
        file.write(reinterpret_cast<const char *>(&rate), 4);
        file.write(reinterpret_cast<const char *>(&byteRate), 4);
        file.write(reinterpret_cast<const char *>(&blockAlign), 2);
        file.write(reinterpret_cast<const char *>(&bits), 2);
        file.write("data", 4);
        file.write(reinterpret_cast<const char *>(&dataBytes), 4);
        file.write(reinterpret_cast<const char *>(samples.data()), dataBytes);
        file.close();
        return !file.fail();
    }

    std::wstring FriendlyName(IMMDevice *device)
    {
        CComPtr<IPropertyStore> store;
        PROPVARIANT value;
        PropVariantInit(&value);
        std::wstring name = L"(unknown)";
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) &&
            SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
        {
            name = value.pwszVal;
        }
        PropVariantClear(&value);
        return name;
    }

    WAVEFORMATEX MonoFloatFormat()
    {
        WAVEFORMATEX format = {};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = 1;
        format.nSamplesPerSec = kSampleRateHz;
        format.wBitsPerSample = 32;
        format.nBlockAlign = sizeof(float);
        format.nAvgBytesPerSec = kSampleRateHz * sizeof(float);
        return format;
    }

#define CHECK_HR(expr)                                                                              \
    do                                                                                              \
    {                                                                                               \
        const HRESULT hrCheck = (expr);                                                             \
        if (FAILED(hrCheck))                                                                        \
        {                                                                                           \
            fprintf(stderr, "  %s failed: 0x%08lX\n", #expr, static_cast<unsigned long>(hrCheck)); \
            return hrCheck;                                                                         \
        }                                                                                           \
    } while (0)

    // Fit device position against QPC over the whole run. A single pair of
    // positions can be off by a full engine period on USB audio devices.
    struct ClockSpan
    {
        CComPtr<IAudioClock> clock;
        UINT64 frequency = 0, firstPosition = 0, firstTimestamp = 0;
        double count = 0, sumX = 0, sumY = 0, sumXX = 0, sumXY = 0;

        void Begin(IAudioClient *client)
        {
            if (SUCCEEDED(client->GetService(IID_PPV_ARGS(&clock))))
                clock->GetFrequency(&frequency);
        }

        void Sample()
        {
            UINT64 position = 0, timestamp = 0;
            if (!frequency || clock->GetPosition(&position, &timestamp) != S_OK) return;
            if (!count)
            {
                firstPosition = position;
                firstTimestamp = timestamp;
            }
            if (timestamp < firstTimestamp || position < firstPosition) return;
            const double x = static_cast<double>(timestamp - firstTimestamp) / 1.0e7;
            const double y = static_cast<double>(position - firstPosition) / static_cast<double>(frequency);
            ++count;
            sumX += x;
            sumY += y;
            sumXX += x * x;
            sumXY += x * y;
        }

        double Rate() const
        {
            const double denominator = count * sumXX - sumX * sumX;
            return denominator > 0 ? (count * sumXY - sumX * sumY) / denominator : 0;
        }
    };

    HRESULT RunSession(IMMDevice *renderDevice,
                       IMMDevice *captureDevice,
                       bool raw,
                       const std::vector<float> &farSpeech,
                       std::vector<float> &recorded)
    {
        const WAVEFORMATEX format = MonoFloatFormat();
        const DWORD convertFlags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        CComPtr<IAudioClient2> captureClient;
        CHECK_HR(captureDevice->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void **>(&captureClient)));
        AudioClientProperties properties = {};
        properties.cbSize = sizeof(properties);
        properties.eCategory = AudioCategory_Communications;
        properties.Options = raw ? AUDCLNT_STREAMOPTIONS_RAW : AUDCLNT_STREAMOPTIONS_NONE;
        CHECK_HR(captureClient->SetClientProperties(&properties));
        CHECK_HR(captureClient->Initialize(AUDCLNT_SHAREMODE_SHARED, convertFlags, kBufferDuration, 0, &format, nullptr));

        CComPtr<IAudioClient2> renderClient;
        CHECK_HR(renderDevice->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void **>(&renderClient)));
        properties.Options = AUDCLNT_STREAMOPTIONS_NONE;
        CHECK_HR(renderClient->SetClientProperties(&properties));
        CHECK_HR(renderClient->Initialize(AUDCLNT_SHAREMODE_SHARED, convertFlags, kBufferDuration * 5, 0, &format, nullptr));

        CComPtr<IAudioCaptureClient> capture;
        CComPtr<IAudioRenderClient> render;
        CHECK_HR(captureClient->GetService(IID_PPV_ARGS(&capture)));
        CHECK_HR(renderClient->GetService(IID_PPV_ARGS(&render)));

        UINT32 renderBufferFrames = 0;
        CHECK_HR(renderClient->GetBufferSize(&renderBufferFrames));

        recorded.clear();
        recorded.reserve(farSpeech.size() + kSampleRateHz);
        size_t played = 0;
        const size_t tail = kSampleRateHz / 2;

        CHECK_HR(captureClient->Start());
        CHECK_HR(renderClient->Start());
        ClockSpan mic, speaker;
        bool started = false;
        const ULONGLONG deadline = GetTickCount64() + farSpeech.size() * 1000 / kSampleRateHz + 5000;
        while (recorded.size() < farSpeech.size() + tail)
        {
            if (GetTickCount64() > deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            if (!started && recorded.size() >= kSampleRateHz)
            {
                mic.Begin(captureClient);
                speaker.Begin(renderClient);
                started = true;
            }
            if (started)
            {
                mic.Sample();
                speaker.Sample();
            }
            UINT32 padding = 0;
            CHECK_HR(renderClient->GetCurrentPadding(&padding));
            const UINT32 writable = renderBufferFrames - padding;
            if (writable > 0)
            {
                BYTE *buffer = nullptr;
                CHECK_HR(render->GetBuffer(writable, &buffer));
                float *out = reinterpret_cast<float *>(buffer);
                for (UINT32 i = 0; i < writable; ++i, ++played)
                {
                    out[i] = (played < farSpeech.size()) ? farSpeech[played] * kPlaybackGain : 0.0f;
                }
                CHECK_HR(render->ReleaseBuffer(writable, 0));
            }

            UINT32 packet = 0;
            CHECK_HR(capture->GetNextPacketSize(&packet));
            while (packet > 0)
            {
                BYTE *data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                CHECK_HR(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr));
                const float *in = reinterpret_cast<const float *>(data);
                for (UINT32 i = 0; i < frames; ++i)
                {
                    recorded.push_back(((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) ? 0.0f : in[i]);
                }
                CHECK_HR(capture->ReleaseBuffer(frames));
                CHECK_HR(capture->GetNextPacketSize(&packet));
            }
            Sleep(5);
        }

        const double micRate = mic.Rate();
        const double speakerRate = speaker.Rate();
        if (micRate && speakerRate)
            wprintf(L"  Estimated capture/render clock skew %+.1f ppm\n", 1.0e6 * (micRate / speakerRate - 1.0));
        StreamEffects::Effects effects;
        const HRESULT query = StreamEffects::Query(captureClient, effects);
        if (SUCCEEDED(query))
            wprintf(L"  Windows reports AEC %s, noise suppression %s\n", effects.aec ? L"on" : L"off",
                    effects.noiseSuppression ? L"on" : L"off");
        else wprintf(L"  Effects unavailable (0x%08lX)\n", static_cast<DWORD>(query));
        CComHeapPtr<wchar_t> id;
        if (SUCCEEDED(captureDevice->GetId(&id))) StreamEffects::PrintCounters(id);
        renderClient->Stop();
        captureClient->Stop();
        return S_OK;
    }

    double RmsDb(const std::vector<float> &signal, size_t begin, size_t end)
    {
        double sum = 0.0;
        end = (std::min)(end, signal.size());
        for (size_t i = begin; i < end; ++i)
        {
            sum += static_cast<double>(signal[i]) * signal[i];
        }
        const double mean = (end > begin) ? sum / static_cast<double>(end - begin) : 0.0;
        return 10.0 * std::log10((std::max)(mean, 1.0e-20));
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 3)
    {
        fwprintf(stderr, L"usage: %s <far.wav> <output-dir>\n", argv[0]);
        return 2;
    }

    std::vector<float> farSpeech;
    if (!ReadWavMono16(argv[1], farSpeech) || farSpeech.size() <= kWarmupSeconds * kSampleRateHz)
    {
        fprintf(stderr, "Could not read far-end speech.\n");
        return 2;
    }
    const std::wstring outputDir = argv[2];

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
    {
        return 2;
    }

    CComPtr<IMMDeviceEnumerator> enumerator;
    CComPtr<IMMDevice> renderDevice;
    CComPtr<IMMDevice> captureDevice;
    if (FAILED(enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eCommunications, &renderDevice)) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &captureDevice)))
    {
        fprintf(stderr, "Default communications endpoints not found.\n");
        return 2;
    }
    wprintf(L"Render:  %s\nCapture: %s\n", FriendlyName(renderDevice).c_str(), FriendlyName(captureDevice).c_str());

    struct Run
    {
        const wchar_t *name;
        bool raw;
        double levelDb;
    } runs[] = {
        {L"communications", false, 0.0},
        {L"raw", true, 0.0},
    };

    const size_t begin = static_cast<size_t>(kWarmupSeconds * kSampleRateHz);
    for (Run &run : runs)
    {
        std::vector<float> recorded;
        if (FAILED(RunSession(renderDevice, captureDevice, run.raw, farSpeech, recorded)))
        {
            wprintf(L"%s session failed\n", run.name);
            return 1;
        }
        if (!WriteWavFloat(outputDir + L"\\live-" + run.name + L".wav", recorded))
        {
            fwprintf(stderr, L"Could not write %s recording to %s\n", run.name, outputDir.c_str());
            return 1;
        }
        run.levelDb = RmsDb(recorded, begin, farSpeech.size());
        wprintf(L"%-15s echo level %.1f dBFS (%zu frames recorded)\n", run.name, run.levelDb, recorded.size());
        wprintf(L"  Recorded level per second (dBFS)");
        for (size_t i = 0; i + kSampleRateHz <= farSpeech.size(); i += kSampleRateHz)
            wprintf(L" %.1f", RmsDb(recorded, i, i + kSampleRateHz));
        wprintf(L"\n");
        Sleep(1000);
    }

    wprintf(L"Recorded level reduction of communications vs RAW: %.1f dB\n", runs[1].levelDb - runs[0].levelDb);
    captureDevice.Release();
    renderDevice.Release();
    enumerator.Release();
    CoUninitialize();
    return 0;
}
