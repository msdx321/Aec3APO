//
// AecSmokeTest.cpp
//
// Offline smoke test for the built AecApo.dll. The APO is created through
// DllGetClassObject, the same way audiodg loads it, and driven with a far-end
// loopback stream plus a capture stream that contains a simulated room echo.
// Echo return loss enhancement (ERLE) is measured with and without the render
// reference so the echo canceller's contribution is separated from RNNoise and
// the voice enhancer.
//

#include <windows.h>
#include <atlbase.h>
#include <audioenginebaseapo.h>
#include <audioengineextensionapo.h>
#include <AudioAPOTypes.h>
#include <audiomediatype.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    constexpr CLSID kAecApoClsid = {0xFFC5F744, 0x2AE1, 0x4761, {0x84, 0x78, 0xFC, 0xD6, 0x5F, 0x3E, 0x09, 0xC7}};
    constexpr GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    constexpr GUID kModeCommunications = {0x98951333, 0xB9CD, 0x48B1, {0xA0, 0xA3, 0xFF, 0x40, 0x68, 0x2D, 0x73, 0xF7}};
    constexpr GUID kModeRaw = {0x9E90EA20, 0xB493, 0x4FD1, {0xA1, 0xA8, 0x7E, 0x13, 0x61, 0xA9, 0x56, 0xCF}};

    // Speech fixtures, the render endpoint, and the simulated room all run at 48 kHz.
    constexpr int kSourceRateHz = 48000;
    constexpr UINT32 kRenderChannels = 2;
    constexpr DWORD kAuxInputId = 1;
    constexpr double kWarmupSeconds = 4.0;
    constexpr double kMicNoiseRms = 1.0e-4;
    constexpr float kNearGain = 0.5f;
    constexpr double kMinAecGainDb = 10.0;
    constexpr double kMaxNearLossDb = 6.0;

    using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);

    struct Scenario
    {
        const char *name;
        int echoDelayMs;     // Acoustic delay relative to the render timestamps.
        int renderOffsetMs;  // Shifts render timestamps so render and capture periods are out of phase.
        int captureRateHz;   // 48000 or 16000; the render stream always runs at 48 kHz.
        UINT32 periodFrames; // Engine period in 48 kHz frames.
        bool feedReference;
        bool farEnd;
        bool nearEnd;
        GUID mode;
    };

    // --- WAV helpers --------------------------------------------------------

    bool ReadWavMono16(const std::wstring &path, std::vector<float> &samples, int &sampleRateHz)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
        {
            return false;
        }

        std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (data.size() < 12 || std::string(data.data(), 4) != "RIFF" || std::string(data.data() + 8, 4) != "WAVE")
        {
            return false;
        }

        uint16_t channels = 0;
        uint16_t bitsPerSample = 0;
        size_t offset = 12;
        while (offset + 8 <= data.size())
        {
            const std::string id(data.data() + offset, 4);
            uint32_t size = 0;
            memcpy(&size, data.data() + offset + 4, sizeof(size));
            const size_t body = offset + 8;
            if (body + size > data.size())
            {
                size = static_cast<uint32_t>(data.size() - body);
            }

            if (id == "fmt ")
            {
                memcpy(&channels, data.data() + body + 2, sizeof(channels));
                uint32_t rate = 0;
                memcpy(&rate, data.data() + body + 4, sizeof(rate));
                memcpy(&bitsPerSample, data.data() + body + 14, sizeof(bitsPerSample));
                sampleRateHz = static_cast<int>(rate);
            }
            else if (id == "data")
            {
                if (channels != 1 || bitsPerSample != 16)
                {
                    return false;
                }

                const size_t count = size / sizeof(int16_t);
                samples.resize(count);
                for (size_t i = 0; i < count; ++i)
                {
                    int16_t value = 0;
                    memcpy(&value, data.data() + body + (i * sizeof(int16_t)), sizeof(value));
                    samples[i] = static_cast<float>(value) / 32768.0f;
                }
                return true;
            }

            offset = body + size + (size & 1u);
        }

        return false;
    }

    void WriteWavFloat(const std::wstring &path, const std::vector<float> &samples, int sampleRateHz)
    {
        std::ofstream file(path, std::ios::binary);
        const uint32_t dataBytes = static_cast<uint32_t>(samples.size() * sizeof(float));
        const uint32_t riffBytes = 36 + dataBytes;
        const uint16_t format = 3;
        const uint16_t channels = 1;
        const uint32_t rate = static_cast<uint32_t>(sampleRateHz);
        const uint32_t byteRate = rate * sizeof(float);
        const uint16_t blockAlign = sizeof(float);
        const uint16_t bits = 32;
        const uint32_t fmtBytes = 16;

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
    }

    // --- Signal helpers -----------------------------------------------------

    class Lcg
    {
    public:
        explicit Lcg(uint32_t seed) : m_state(seed) {}

        // Uniform in [-1, 1).
        double Next()
        {
            m_state = (m_state * 1664525u) + 1013904223u;
            return (static_cast<double>(m_state >> 8) / static_cast<double>(1u << 23)) - 1.0;
        }

    private:
        uint32_t m_state;
    };

    // Direct path plus a few discrete reflections and a decaying diffuse tail.
    std::vector<float> MakeRoomImpulseResponse(int delayMs)
    {
        const size_t delay = static_cast<size_t>(kSourceRateHz) * delayMs / 1000;
        const size_t tail = kSourceRateHz / 10; // 100 ms
        std::vector<float> rir(delay + tail, 0.0f);

        rir[delay] = 0.5f;
        rir[delay + 37] += -0.22f;
        rir[delay + 113] += 0.15f;
        rir[delay + 290] += -0.09f;
        rir[delay + 811] += 0.05f;

        Lcg rng(0x5eed);
        for (size_t i = 0; i < tail; ++i)
        {
            const double decay = std::exp(-static_cast<double>(i) / (0.025 * kSourceRateHz));
            rir[delay + i] += static_cast<float>(0.04 * decay * rng.Next());
        }

        return rir;
    }

    std::vector<float> Convolve(const std::vector<float> &signal, const std::vector<float> &rir)
    {
        std::vector<size_t> taps;
        for (size_t k = 0; k < rir.size(); ++k)
        {
            if (rir[k] != 0.0f)
            {
                taps.push_back(k);
            }
        }

        std::vector<float> out(signal.size(), 0.0f);
        for (size_t n = 0; n < signal.size(); ++n)
        {
            double acc = 0.0;
            for (size_t k : taps)
            {
                if (k > n)
                {
                    break;
                }
                acc += static_cast<double>(rir[k]) * signal[n - k];
            }
            out[n] = static_cast<float>(acc);
        }

        return out;
    }

    // Windowed-sinc anti-alias filter followed by integer decimation. Models a mic
    // endpoint that runs at a lower rate than the 48 kHz room.
    std::vector<float> Decimate(const std::vector<float> &signal, int factor)
    {
        if (factor == 1)
        {
            return signal;
        }

        constexpr int kTaps = 95;
        constexpr double kPi = 3.14159265358979323846;
        const double cutoff = 0.45 / factor;
        std::vector<double> h(kTaps);
        for (int k = 0; k < kTaps; ++k)
        {
            const double m = k - ((kTaps - 1) / 2.0);
            const double sinc = (m == 0.0) ? 2.0 * cutoff : std::sin(2.0 * kPi * cutoff * m) / (kPi * m);
            const double window = 0.42 - (0.5 * std::cos(2.0 * kPi * k / (kTaps - 1))) +
                                  (0.08 * std::cos(4.0 * kPi * k / (kTaps - 1)));
            h[k] = sinc * window;
        }

        std::vector<float> out(signal.size() / factor, 0.0f);
        for (size_t m = 0; m < out.size(); ++m)
        {
            const size_t n = m * factor;
            double acc = 0.0;
            for (int k = 0; k < kTaps && static_cast<size_t>(k) <= n; ++k)
            {
                acc += h[k] * signal[n - k];
            }
            out[m] = static_cast<float>(acc);
        }
        return out;
    }

    double Energy(const std::vector<float> &signal, size_t begin)
    {
        double sum = 0.0;
        for (size_t i = begin; i < signal.size(); ++i)
        {
            sum += static_cast<double>(signal[i]) * signal[i];
        }
        return sum;
    }

    double ToDb(double ratio)
    {
        return 10.0 * std::log10((std::max)(ratio, 1.0e-20));
    }

    // Peak normalized cross-correlation of out against ref for lags 0..maxLag.
    double PeakCorrelation(const std::vector<float> &out, const std::vector<float> &ref, size_t begin, size_t maxLag)
    {
        double best = 0.0;
        for (size_t lag = 0; lag <= maxLag; lag += 4)
        {
            double xy = 0.0;
            double xx = 0.0;
            double yy = 0.0;
            for (size_t i = begin + lag; i < out.size() && (i - lag) < ref.size(); ++i)
            {
                const double x = out[i];
                const double y = ref[i - lag];
                xy += x * y;
                xx += x * x;
                yy += y * y;
            }
            if (xx > 0.0 && yy > 0.0)
            {
                best = (std::max)(best, std::fabs(xy) / std::sqrt(xx * yy));
            }
        }
        return best;
    }

    // --- APO driver ---------------------------------------------------------

    HRESULT CreateFloatMediaType(UINT32 channels, int sampleRateHz, IAudioMediaType **mediaType)
    {
        UNCOMPRESSEDAUDIOFORMAT format = {};
        format.guidFormatType = kSubtypeFloat;
        format.dwSamplesPerFrame = channels;
        format.dwBytesPerSampleContainer = sizeof(float);
        format.dwValidBitsPerSample = 32;
        format.fFramesPerSecond = static_cast<float>(sampleRateHz);
        format.dwChannelMask = (channels == 2) ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT) : SPEAKER_FRONT_CENTER;
        return CreateAudioMediaTypeFromUncompressedAudioFormat(&format, mediaType);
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

    HRESULT RunApo(DllGetClassObjectFn getClassObject,
                   const Scenario &scenario,
                   const std::vector<float> &render,
                   const std::vector<float> &capture,
                   std::vector<float> &output)
    {
        CComPtr<IClassFactory> factory;
        CHECK_HR(getClassObject(kAecApoClsid, IID_PPV_ARGS(&factory)));

        CComPtr<IAudioProcessingObject> apo;
        CHECK_HR(factory->CreateInstance(nullptr, IID_PPV_ARGS(&apo)));

        CComQIPtr<IAudioProcessingObjectRT> apoRt(apo);
        CComQIPtr<IAudioProcessingObjectConfiguration> apoConfig(apo);
        CComQIPtr<IApoAuxiliaryInputConfiguration> auxConfig(apo);
        CComQIPtr<IApoAuxiliaryInputRT> auxRt(apo);
        if (!apoRt || !apoConfig || !auxConfig || !auxRt)
        {
            fprintf(stderr, "  APO is missing a required interface\n");
            return E_NOINTERFACE;
        }

        APOInitSystemEffects2 init = {};
        init.APOInit.cbSize = sizeof(init);
        init.APOInit.clsid = kAecApoClsid;
        init.AudioProcessingMode = scenario.mode;
        CHECK_HR(apo->Initialize(sizeof(init), reinterpret_cast<BYTE *>(&init)));

        CComPtr<IAudioMediaType> captureType;
        CComPtr<IAudioMediaType> renderType;
        CHECK_HR(CreateFloatMediaType(1, scenario.captureRateHz, &captureType));
        CHECK_HR(CreateFloatMediaType(kRenderChannels, kSourceRateHz, &renderType));

        const UINT32 renderPeriod = scenario.periodFrames;
        const UINT32 capturePeriod = renderPeriod / (kSourceRateHz / scenario.captureRateHz);
        std::vector<float> renderBuffer(static_cast<size_t>(renderPeriod) * kRenderChannels, 0.0f);
        std::vector<float> captureBuffer(capturePeriod, 0.0f);
        std::vector<float> outputBuffer(capturePeriod, 0.0f);

        APO_CONNECTION_DESCRIPTOR renderDesc = {APO_CONNECTION_BUFFER_TYPE_EXTERNAL,
                                                reinterpret_cast<UINT_PTR>(renderBuffer.data()), renderPeriod,
                                                renderType, APO_CONNECTION_DESCRIPTOR_SIGNATURE};
        APO_CONNECTION_DESCRIPTOR inputDesc = {APO_CONNECTION_BUFFER_TYPE_EXTERNAL,
                                               reinterpret_cast<UINT_PTR>(captureBuffer.data()), capturePeriod,
                                               captureType, APO_CONNECTION_DESCRIPTOR_SIGNATURE};
        APO_CONNECTION_DESCRIPTOR outputDesc = {APO_CONNECTION_BUFFER_TYPE_EXTERNAL,
                                                reinterpret_cast<UINT_PTR>(outputBuffer.data()), capturePeriod,
                                                captureType, APO_CONNECTION_DESCRIPTOR_SIGNATURE};

        CHECK_HR(auxConfig->AddAuxiliaryInput(kAuxInputId, 0, nullptr, &renderDesc));
        if (auxConfig->AddAuxiliaryInput(kAuxInputId + 1, 0, nullptr, &renderDesc) != APOERR_NUM_CONNECTIONS_INVALID)
        {
            fprintf(stderr, "  A second auxiliary input was not rejected\n");
            return E_FAIL;
        }

        APO_CONNECTION_DESCRIPTOR *inputs[] = {&inputDesc};
        APO_CONNECTION_DESCRIPTOR *outputs[] = {&outputDesc};
        CHECK_HR(apoConfig->LockForProcess(1, inputs, 1, outputs));

        HNSTIME latency = 0;
        CHECK_HR(apo->GetLatency(&latency));
        LARGE_INTEGER frequency = {};
        LARGE_INTEGER now = {};
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&now);
        const UINT64 ticksPerSecond = static_cast<UINT64>(frequency.QuadPart);
        const UINT64 baseQpc = static_cast<UINT64>(now.QuadPart);
        const UINT64 renderOffsetQpc = (ticksPerSecond * scenario.renderOffsetMs) / 1000;

        APO_CONNECTION_PROPERTY_V2 renderProp = {};
        APO_CONNECTION_PROPERTY_V2 inputProp = {};
        APO_CONNECTION_PROPERTY_V2 outputProp = {};
        APO_CONNECTION_PROPERTY *inputProps[] = {&inputProp.property};
        APO_CONNECTION_PROPERTY *outputProps[] = {&outputProp.property};

        output.assign(capture.size(), 0.0f);
        const size_t periods = capture.size() / capturePeriod;
        UINT64 totalTicks = 0;
        UINT64 worstTicks = 0;
        for (size_t p = 0; p < periods; ++p)
        {
            const size_t renderFirst = p * renderPeriod;
            const size_t captureFirst = p * capturePeriod;
            const UINT64 qpc = baseQpc + ((static_cast<UINT64>(renderFirst) * ticksPerSecond) / kSourceRateHz);

            // The loopback for an engine pass arrives before the capture pass that may contain its echo.
            if (scenario.feedReference && renderFirst + renderPeriod <= render.size())
            {
                for (UINT32 i = 0; i < renderPeriod; ++i)
                {
                    for (UINT32 c = 0; c < kRenderChannels; ++c)
                    {
                        renderBuffer[(i * kRenderChannels) + c] = render[renderFirst + i];
                    }
                }
                renderProp.property = {reinterpret_cast<UINT_PTR>(renderBuffer.data()), renderPeriod, BUFFER_VALID,
                                       APO_CONNECTION_PROPERTY_V2_SIGNATURE};
                renderProp.u64QPCTime = qpc + renderOffsetQpc;
                auxRt->AcceptInput(kAuxInputId, &renderProp.property);
            }

            std::copy_n(capture.begin() + captureFirst, capturePeriod, captureBuffer.begin());
            inputProp.property = {reinterpret_cast<UINT_PTR>(captureBuffer.data()), capturePeriod, BUFFER_VALID,
                                  APO_CONNECTION_PROPERTY_V2_SIGNATURE};
            inputProp.u64QPCTime = qpc;
            outputProp.property = {reinterpret_cast<UINT_PTR>(outputBuffer.data()), 0, BUFFER_SILENT,
                                   APO_CONNECTION_PROPERTY_V2_SIGNATURE};
            outputProp.u64QPCTime = qpc;

            LARGE_INTEGER start, end;
            QueryPerformanceCounter(&start);
            apoRt->APOProcess(1, inputProps, 1, outputProps);
            QueryPerformanceCounter(&end);
            const UINT64 elapsed = end.QuadPart - start.QuadPart;
            totalTicks += elapsed;
            worstTicks = (std::max)(worstTicks, elapsed);
            if (outputProp.property.u32ValidFrameCount != capturePeriod)
            {
                fprintf(stderr, "  APOProcess returned %u frames, expected %u\n",
                        outputProp.property.u32ValidFrameCount, capturePeriod);
                return E_FAIL;
            }
            std::copy_n(outputBuffer.begin(), capturePeriod, output.begin() + captureFirst);
        }

        const double us = 1.0e6 / static_cast<double>(ticksPerSecond);
        printf("%-28s %8.2f %8.1f %9.1f ", scenario.name, static_cast<double>(latency) / 10000.0,
               us * totalTicks / periods, us * worstTicks);
        CHECK_HR(apoConfig->UnlockForProcess());
        CHECK_HR(auxConfig->RemoveAuxiliaryInput(kAuxInputId));
        return S_OK;
    }

    std::wstring Widen(const char *text)
    {
        return std::wstring(text, text + strlen(text));
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 5)
    {
        fwprintf(stderr, L"usage: %s <AecApo.dll> <far.wav> <near.wav> <output-dir>\n", argv[0]);
        return 2;
    }

    const std::wstring dllPath = argv[1];
    const std::wstring outputDir = argv[4];

    std::vector<float> farSpeech;
    std::vector<float> nearSpeech;
    int farRate = 0;
    int nearRate = 0;
    if (!ReadWavMono16(argv[2], farSpeech, farRate) || !ReadWavMono16(argv[3], nearSpeech, nearRate) ||
        farRate != kSourceRateHz || nearRate != kSourceRateHz)
    {
        fprintf(stderr, "Speech inputs must be 48 kHz mono 16-bit WAV files.\n");
        return 2;
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
    {
        return 2;
    }

    HMODULE module = LoadLibraryW(dllPath.c_str());
    if (module == nullptr)
    {
        fwprintf(stderr, L"LoadLibrary(%s) failed: %lu\n", dllPath.c_str(), GetLastError());
        return 2;
    }

    auto getClassObject = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(module, "DllGetClassObject"));
    if (getClassObject == nullptr)
    {
        fprintf(stderr, "DllGetClassObject export not found.\n");
        return 2;
    }

    const size_t length = (std::max)(farSpeech.size(), nearSpeech.size());
    farSpeech.resize(length, 0.0f);
    nearSpeech.resize(length, 0.0f);
    if (length <= static_cast<size_t>(kWarmupSeconds * kSourceRateHz * 2))
    {
        fprintf(stderr, "Speech inputs are too short.\n");
        return 2;
    }

    // {name, echo ms, render offset ms, capture Hz, period, reference, far, near, mode}
    const Scenario scenarios[] = {
        {"echo-no-reference", 40, 0, 48000, 480, false, true, false, kModeCommunications},
        {"echo-delay-0ms", 0, 0, 48000, 480, true, true, false, kModeCommunications},
        {"echo-delay-10ms", 10, 0, 48000, 480, true, true, false, kModeCommunications},
        {"echo-delay-40ms", 40, 0, 48000, 480, true, true, false, kModeCommunications},
        {"echo-delay-100ms", 100, 0, 48000, 480, true, true, false, kModeCommunications},
        {"echo-delay-200ms", 200, 0, 48000, 480, true, true, false, kModeCommunications},
        {"echo-2ms-render-phase-5ms", 2, 5, 48000, 480, true, true, false, kModeCommunications},
        {"echo-40ms-raw-mode", 40, 0, 48000, 480, true, true, false, kModeRaw},
        {"echo-40ms-3ms-period", 40, 0, 48000, 144, true, true, false, kModeCommunications},
        {"mic16k-no-reference", 2, 0, 16000, 480, false, true, false, kModeCommunications},
        {"mic16k-echo-2ms", 2, 0, 16000, 480, true, true, false, kModeCommunications},
        {"mic16k-echo-40ms", 40, 0, 16000, 480, true, true, false, kModeCommunications},
        {"near-only", 40, 0, 48000, 480, true, false, true, kModeCommunications},
        {"double-talk", 40, 0, 48000, 480, true, true, true, kModeCommunications},
    };

    printf("%-28s %8s %8s %9s %10s %12s %10s %10s\n", "scenario", "delay-ms", "mean-us", "max-us", "ERLE(dB)", "near(dB)", "corrNear", "corrEcho");

    double controlErle48k = 0.0;
    double controlErle16k = 0.0;
    double worstAecGain = 1.0e9;
    const char *worstAecScenario = "";
    double nearLevel = 0.0;
    bool allRan = true;

    for (const Scenario &scenario : scenarios)
    {
        const int decimation = kSourceRateHz / scenario.captureRateHz;
        const std::vector<float> silence(length, 0.0f);
        const std::vector<float> &render = scenario.farEnd ? farSpeech : silence;

        // Render timestamps run renderOffsetMs late, so the echo lands that much later in sample terms.
        const std::vector<float> echo48 =
            Convolve(render, MakeRoomImpulseResponse(scenario.echoDelayMs + scenario.renderOffsetMs));

        Lcg noise(1234);
        std::vector<float> capture48(length);
        std::vector<float> near48(length);
        for (size_t i = 0; i < length; ++i)
        {
            near48[i] = scenario.nearEnd ? nearSpeech[i] * kNearGain : 0.0f;
            capture48[i] = echo48[i] + near48[i] + static_cast<float>(kMicNoiseRms * 1.7320508 * noise.Next());
        }

        const std::vector<float> capture = Decimate(capture48, decimation);
        const std::vector<float> echo = Decimate(echo48, decimation);
        const std::vector<float> nearRef = Decimate(near48, decimation);

        std::vector<float> output;
        if (FAILED(RunApo(getClassObject, scenario, render, capture, output)))
        {
            printf("%-28s FAILED\n", scenario.name);
            allRan = false;
            continue;
        }

        WriteWavFloat(outputDir + L"\\" + Widen(scenario.name) + L".wav", output, scenario.captureRateHz);
        const std::string name = scenario.name;
        if (name == "double-talk")
        {
            WriteWavFloat(outputDir + L"\\double-talk-input.wav", capture, scenario.captureRateHz);
        }

        if (scenario.mode == kModeRaw)
        {
            const size_t processed = capture.size() / scenario.periodFrames * scenario.periodFrames;
            const bool bypass = std::equal(capture.begin(), capture.begin() + processed, output.begin());
            printf("RAW passthrough %s\n", bypass ? "PASS" : "FAIL");
            allRan = allRan && bypass;
            continue;
        }

        const size_t warmup = static_cast<size_t>(kWarmupSeconds * scenario.captureRateHz);
        const size_t maxLag = static_cast<size_t>(scenario.captureRateHz / 20);
        double erleDb = 0.0;
        double nearLevelDb = 0.0;
        double nearCorrelation = 0.0;
        double echoCorrelation = 0.0;
        if (scenario.farEnd && !scenario.nearEnd)
        {
            erleDb = ToDb(Energy(echo, warmup) / Energy(output, warmup));
        }
        if (scenario.nearEnd)
        {
            nearLevelDb = ToDb(Energy(output, warmup) / Energy(nearRef, warmup));
            nearCorrelation = PeakCorrelation(output, nearRef, warmup, maxLag);
            if (scenario.farEnd)
            {
                echoCorrelation = PeakCorrelation(output, echo, warmup, maxLag);
            }
        }

        printf("%10.1f %12.1f %10.2f %10.2f\n", erleDb, nearLevelDb, nearCorrelation,
               echoCorrelation);

        if (!scenario.feedReference && scenario.farEnd)
        {
            (scenario.captureRateHz == 48000 ? controlErle48k : controlErle16k) = erleDb;
        }
        else if (scenario.feedReference && scenario.farEnd && !scenario.nearEnd)
        {
            const double control = (scenario.captureRateHz == 48000) ? controlErle48k : controlErle16k;
            if (erleDb - control < worstAecGain)
            {
                worstAecGain = erleDb - control;
                worstAecScenario = scenario.name;
            }
        }
        if (name == "near-only")
        {
            nearLevel = nearLevelDb;
        }
    }

    // The reference must buy a clear improvement over denoise alone in every echo scenario,
    // and near-end speech must survive the pipeline at a sensible level.
    const bool aecWorks = worstAecGain >= kMinAecGainDb;
    const bool nearPreserved = nearLevel > -kMaxNearLossDb;

    printf("\nWorst AEC gain over the no-reference control: %.1f dB in %s (need >= %.1f) -> %s\n", worstAecGain,
           worstAecScenario, kMinAecGainDb, aecWorks ? "PASS" : "FAIL");
    printf("Near-end level change: %.1f dB (need > -%.1f) -> %s\n", nearLevel, kMaxNearLossDb,
           nearPreserved ? "PASS" : "FAIL");

    FreeLibrary(module);
    CoUninitialize();
    return (allRan && aecWorks && nearPreserved) ? 0 : 1;
}
