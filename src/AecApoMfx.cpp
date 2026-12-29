//
// AecApoMFX.cpp -- Copyright (c) Microsoft Corporation. All rights reserved.
//
// Description:
//
//  Implementation of CAecApoMFX
//

#include <atlbase.h>
#include <atlcom.h>
#include <mmreg.h>
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioenginebaseapo.h>
#include <baseaudioprocessingobject.h>
#include <resource.h>

#include <float.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

#include "AecApo.h"
#include "SampleConverter.h"

#include "speex/speex_resampler.h"
#include "rnnoise.h"

// Resolve CPU support once in this baseline translation unit, outside the audio callbacks.
const bool AudioSampleConverter::kUseAvx2 = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) != FALSE;

static AecSampleFormat GetAecSampleFormat(const UNCOMPRESSEDAUDIOFORMAT &format);
static UINT32 GetBytesPerSample(AecSampleFormat format);
static UINT32 GetValidBitsPerSample(AecSampleFormat format);
static GUID GetFormatSubtype(AecSampleFormat format);

namespace
{
    constexpr int kDefaultSampleRateHz = 48000;
    constexpr int kMaxInputChannels = 16;
    constexpr float kSampleRateMatchToleranceHz = 1.0f;
    constexpr std::array<int, 4> kSupportedSampleRatesHz = {8000, 16000, 32000, 48000};

    constexpr int kFrameDurationDivisor = 100; // 10ms frames (sampleRate / 100)
    constexpr int kRnnoiseSampleRateHz = 48000;
    constexpr float kRnnoisePcmScale = 32768.0f;
    constexpr float kRnnoisePcmInvScale = 1.0f / 32768.0f;
    constexpr int kRenderReferenceToleranceMs = 120;
    constexpr int kRenderDiscontinuityMs = 5;
    // The voice path resamples at maximum quality. The echo reference only needs to be good
    // enough for the adaptive filter, and the default quality's shorter filter keeps its
    // latency (2 ms instead of 8 ms for 48 -> 16 kHz) from making short echo paths non-causal.
    constexpr int kVoiceResamplerQuality = SPEEX_RESAMPLER_QUALITY_MAX;
    constexpr int kRenderReferenceResamplerQuality = SPEEX_RESAMPLER_QUALITY_DEFAULT;

    static float SampleRateDeltaHz(float requestedRateHz, int supportedRateHz)
    {
        return std::fabs(requestedRateHz - static_cast<float>(supportedRateHz));
    }

    static UINT64 QpcDistance(UINT64 lhs, UINT64 rhs)
    {
        return (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
    }

    static bool IsSupportedAecSampleRate(float rate_hz)
    {
        return std::any_of(kSupportedSampleRatesHz.begin(), kSupportedSampleRatesHz.end(),
                           [rate_hz](int rate)
                           {
                               return SampleRateDeltaHz(rate_hz, rate) < kSampleRateMatchToleranceHz;
                           });
    }

    static int GetClosestSupportedSampleRate(float rate_hz)
    {
        auto closest = std::min_element(kSupportedSampleRatesHz.begin(), kSupportedSampleRatesHz.end(),
                                        [rate_hz](int a, int b)
                                        {
                                            const float diffA = SampleRateDeltaHz(rate_hz, a);
                                            const float diffB = SampleRateDeltaHz(rate_hz, b);
                                            return diffA < diffB;
                                        });

        return closest != kSupportedSampleRatesHz.end() ? *closest : kDefaultSampleRateHz;
    }

    static SpeexResamplerRAII::ResamplerStatePtr CreateSpeexFloatResampler(int inputRateHz, int outputRateHz, int quality)
    {
        int err = RESAMPLER_ERR_SUCCESS;
        SpeexResamplerRAII::ResamplerStatePtr resampler(
            speex_resampler_init(1, inputRateHz, outputRateHz, quality, &err));
        if (err != RESAMPLER_ERR_SUCCESS || !resampler)
        {
            return {};
        }

        return resampler;
    }

    template <typename QpcTicksForSamples, typename FrameReady>
    static void QueueAssembledFrames(const float *samples,
                                     size_t sampleCount,
                                     UINT64 firstSampleQpc,
                                     size_t frameSize,
                                     std::vector<float> &assemblyScratch,
                                     size_t &assemblyCount,
                                     UINT64 &assemblyStartQpc,
                                     QpcTicksForSamples qpcTicksForSamples,
                                     FrameReady frameReady)
    {
        if (samples == nullptr || sampleCount == 0 || frameSize == 0 || assemblyScratch.size() < frameSize)
        {
            return;
        }

        UINT64 currentSampleQpc = firstSampleQpc;
        while (sampleCount > 0)
        {
            if (assemblyCount == 0)
            {
                assemblyStartQpc = currentSampleQpc;
            }

            const size_t remaining = frameSize - assemblyCount;
            const size_t chunk = (std::min)(sampleCount, remaining);
            std::copy_n(samples, chunk, assemblyScratch.data() + assemblyCount);

            assemblyCount += chunk;
            samples += chunk;
            sampleCount -= chunk;
            if (currentSampleQpc != 0)
            {
                currentSampleQpc += qpcTicksForSamples(chunk);
            }

            if (assemblyCount == frameSize)
            {
                frameReady(assemblyScratch.data(), assemblyStartQpc);
                assemblyCount = 0;
                assemblyStartQpc = 0;
            }
        }
    }

    struct RequestedFormatInfo
    {
        float sampleRate = static_cast<float>(kDefaultSampleRateHz);
        AecSampleFormat sampleFormat = AecSampleFormat::kUnknown;
        UINT32 channelCount = 1;
    };

    static UNCOMPRESSEDAUDIOFORMAT CreatePreferredUncompressedFormat(
        UINT32 channelCount,
        float requestedSampleRate,
        AecSampleFormat requestedFormat)
    {
        const AecSampleFormat formatType = (requestedFormat != AecSampleFormat::kUnknown)
                                               ? requestedFormat
                                               : AecSampleFormat::kFloat32;

        UNCOMPRESSEDAUDIOFORMAT format = {};
        format.guidFormatType = GetFormatSubtype(formatType);
        format.dwSamplesPerFrame = channelCount;
        format.dwBytesPerSampleContainer = GetBytesPerSample(formatType);
        format.dwValidBitsPerSample = GetValidBitsPerSample(formatType);
        format.fFramesPerSecond = static_cast<float>(GetClosestSupportedSampleRate(requestedSampleRate));
        format.dwChannelMask = KSAUDIO_SPEAKER_DIRECTOUT;
        return format;
    }

    static RequestedFormatInfo GetRequestedFormatInfo(IAudioMediaType *mediaType)
    {
        RequestedFormatInfo info = {};
        if (mediaType == nullptr)
        {
            return info;
        }

        if (const WAVEFORMATEX *audioFormat = mediaType->GetAudioFormat())
        {
            info.channelCount = audioFormat->nChannels;
        }

        UNCOMPRESSEDAUDIOFORMAT uncompressedFormat = {};
        if (SUCCEEDED(mediaType->GetUncompressedAudioFormat(&uncompressedFormat)))
        {
            info.sampleRate = uncompressedFormat.fFramesPerSecond;
            info.sampleFormat = GetAecSampleFormat(uncompressedFormat);
        }

        return info;
    }

    static HRESULT StoreEffectsEvent(HANDLE event, CHandle &target)
    {
        HANDLE copy = nullptr;
        if (event && !DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &copy, EVENT_MODIFY_STATE, FALSE, 0))
            return HRESULT_FROM_WIN32(GetLastError());
        target.Close();
        target.Attach(copy);
        return S_OK;
    }

    // Both discovery APIs must report the same state, including a zero mix.
    static auto DescribeEffects(const AecSettings::Values &settings)
    {
        const auto describe = [](const GUID &id, int mix) {
            return AUDIO_SYSTEMEFFECT{id, FALSE, mix ? AUDIO_SYSTEMEFFECT_STATE_ON : AUDIO_SYSTEMEFFECT_STATE_OFF};
        };
        return std::array{
            describe(AUDIO_EFFECT_TYPE_ACOUSTIC_ECHO_CANCELLATION, settings.EchoPercent()),
            describe(AUDIO_EFFECT_TYPE_NOISE_SUPPRESSION, settings.NoisePercent()),
        };
    }

    template <typename T>
    static HRESULT CopyEffects(const T *source, UINT count, T **effects, UINT *numEffects)
    {
        if (!count) return S_OK;
        auto *copy = static_cast<T *>(CoTaskMemAlloc(count * sizeof(T)));
        if (!copy) return E_OUTOFMEMORY;
        std::copy_n(source, count, copy);
        *effects = copy;
        *numEffects = count;
        return S_OK;
    }
} // namespace

static bool HasSampleLayout(const UNCOMPRESSEDAUDIOFORMAT &format, UINT32 bytesPerSample, UINT32 validBitsPerSample)
{
    return format.dwBytesPerSampleContainer == bytesPerSample &&
           format.dwValidBitsPerSample == validBitsPerSample;
}

static AecSampleFormat GetAecSampleFormat(const UNCOMPRESSEDAUDIOFORMAT &format)
{
    if (format.guidFormatType == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT &&
        HasSampleLayout(format, 4, 32))
    {
        return AecSampleFormat::kFloat32;
    }

    if (format.guidFormatType == KSDATAFORMAT_SUBTYPE_PCM)
    {
        if (HasSampleLayout(format, 2, 16))
        {
            return AecSampleFormat::kPcm16;
        }
        if (HasSampleLayout(format, 3, 24))
        {
            return AecSampleFormat::kPcm24Packed;
        }
        if (HasSampleLayout(format, 4, 24))
        {
            return AecSampleFormat::kPcm24In32;
        }
        if (HasSampleLayout(format, 4, 32))
        {
            return AecSampleFormat::kPcm32;
        }
    }

    return AecSampleFormat::kUnknown;
}

static UINT32 GetBytesPerSample(AecSampleFormat format)
{
    switch (format)
    {
    case AecSampleFormat::kFloat32:
        return 4;
    case AecSampleFormat::kPcm16:
        return 2;
    case AecSampleFormat::kPcm24Packed:
        return 3;
    case AecSampleFormat::kPcm24In32:
    case AecSampleFormat::kPcm32:
        return 4;
    default:
        return 0;
    }
}

static UINT32 GetValidBitsPerSample(AecSampleFormat format)
{
    switch (format)
    {
    case AecSampleFormat::kFloat32:
        return 32;
    case AecSampleFormat::kPcm16:
        return 16;
    case AecSampleFormat::kPcm24Packed:
    case AecSampleFormat::kPcm24In32:
        return 24;
    case AecSampleFormat::kPcm32:
        return 32;
    default:
        return 0;
    }
}

static GUID GetFormatSubtype(AecSampleFormat format)
{
    return (format == AecSampleFormat::kFloat32)
               ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
               : KSDATAFORMAT_SUBTYPE_PCM;
}

static void ExtractMonoSamples(const void *input,
                               AecSampleFormat format,
                               UINT32 frames,
                               UINT32 channels,
                               bool averageChannels,
                               bool inputSilent,
                               float *out)
{
    if (!out || frames == 0)
    {
        return;
    }

    if (inputSilent || input == nullptr || channels == 0)
    {
        std::fill(out, out + frames, 0.0f);
        return;
    }

    switch (format)
    {
    case AecSampleFormat::kFloat32:
        AudioSampleConverter::ExtractMonoSamplesTyped<float>(
            input,
            frames,
            channels,
            averageChannels,
            AudioSampleConverter::ConverterTraits<float>::ToFloat,
            out);
        break;

    case AecSampleFormat::kPcm16:
        AudioSampleConverter::ExtractMonoSamplesTyped<int16_t>(
            input,
            frames,
            channels,
            averageChannels,
            AudioSampleConverter::ConverterTraits<int16_t>::ToFloat,
            out);
        break;

    case AecSampleFormat::kPcm24Packed:
        AudioSampleConverter::ExtractMonoSamplesPcm24Packed(input, frames, channels, averageChannels, out);
        break;

    case AecSampleFormat::kPcm24In32:
        AudioSampleConverter::ExtractMonoSamplesInt32_PCM24In32(input, frames, channels, averageChannels, out);
        break;

    case AecSampleFormat::kPcm32:
        AudioSampleConverter::ExtractMonoSamplesInt32_PCM32(input, frames, channels, averageChannels, out);
        break;

    default:
        std::fill(out, out + frames, 0.0f);
        break;
    }
}

static void WriteMonoSamples(void *output,
                             AecSampleFormat format,
                             UINT32 frames,
                             UINT32 channels,
                             const float *mono)
{
    if (!output || !mono || frames == 0 || channels == 0)
    {
        return;
    }

    switch (format)
    {
    case AecSampleFormat::kFloat32:
        AudioSampleConverter::WriteMonoSamplesTyped<float>(
            output,
            frames,
            channels,
            AudioSampleConverter::ConverterTraits<float>::FromFloat,
            mono);
        break;

    case AecSampleFormat::kPcm16:
        AudioSampleConverter::WriteMonoSamplesTyped<int16_t>(
            output,
            frames,
            channels,
            AudioSampleConverter::ConverterTraits<int16_t>::FromFloat,
            mono);
        break;

    case AecSampleFormat::kPcm24Packed:
        AudioSampleConverter::WriteMonoSamplesPcm24Packed(output, frames, channels, mono);
        break;

    case AecSampleFormat::kPcm24In32:
        AudioSampleConverter::WriteMonoSamplesInt32_PCM24In32(output, frames, channels, mono);
        break;

    case AecSampleFormat::kPcm32:
        AudioSampleConverter::WriteMonoSamplesInt32_PCM32(output, frames, channels, mono);
        break;

    default:
        break;
    }
}

// Static declaration of the APO_REG_PROPERTIES structure
// associated with this APO.  The number in <> brackets is the
// number of IIDs supported by this APO.  If more than one, then additional
// IIDs are added at the end
#pragma warning(disable : 4815)
const AVRT_DATA CRegAPOProperties<1> CAecApoMFX::sm_RegProperties(
    __uuidof(AecApoMFX),                                                                 // clsid of this APO
    L"Aec3Apo",                                                                          // friendly name of this APO
    L"Copyright (c) msdx321",                                                            // copyright info
    1,                                                                                   // major version #
    1,                                                                                   // minor version #
    __uuidof(IAudioProcessingObject),                                                    // iid of primary interface
    (APO_FLAG)(APO_FLAG_BITSPERSAMPLE_MUST_MATCH | APO_FLAG_FRAMESPERSECOND_MUST_MATCH),
    DEFAULT_APOREG_MININPUTCONNECTIONS,
    DEFAULT_APOREG_MAXINPUTCONNECTIONS,
    DEFAULT_APOREG_MINOUTPUTCONNECTIONS,
    DEFAULT_APOREG_MAXOUTPUTCONNECTIONS,
    DEFAULT_APOREG_MAXINSTANCES);

//-------------------------------------------------------------------------
// Helper Methods
//-------------------------------------------------------------------------

UINT64 CAecApoMFX::SamplesToQpcTicks(size_t sampleCount, int sampleRateHz) const
{
    if (sampleCount == 0 || sampleRateHz <= 0 || m_qpcTicksPerSecond == 0)
    {
        return 0;
    }

    return ((static_cast<UINT64>(sampleCount) * m_qpcTicksPerSecond) +
            (static_cast<UINT64>(sampleRateHz) / 2)) /
           static_cast<UINT64>(sampleRateHz);
}

void CAecApoMFX::ResetRenderReferenceState()
{
    m_renderAssemblyCount = 0;
    m_renderAssemblyStartQpc = 0;
    m_nextRenderQpc = 0;
    m_renderReferenceReadCounter.store(0, std::memory_order_relaxed);
    m_renderReferenceWriteCounter.store(0, std::memory_order_relaxed);
    m_renderReferenceValidFrom.store(0, std::memory_order_relaxed);
}

void CAecApoMFX::EffectMix::Initialize(size_t latency, size_t frameSize, int percent)
{
    history.assign(latency + frameSize, 0.0f);
    cursor = 0;
    previous = percent;
}

// Keep one frame plus the effect's delay so the oldest frame lines up with its output.
void CAecApoMFX::EffectMix::SaveInput(const std::vector<float> &frame)
{
    const size_t first = (std::min)(frame.size(), history.size() - cursor);
    std::copy_n(frame.data(), first, history.data() + cursor);
    std::copy_n(frame.data() + first, frame.size() - first, history.data());
    cursor = (cursor + frame.size()) % history.size();
}

void CAecApoMFX::EffectMix::Blend(std::vector<float> &frame, int percent)
{
    if (previous == 100 && percent == 100) return;

    size_t read = cursor;
    const float start = previous * 0.01f;
    const float step = (percent - previous) * 0.01f / static_cast<float>(frame.size());
    for (size_t i = 0; i < frame.size(); ++i)
    {
        const float wet = start + step * static_cast<float>(i + 1);
        frame[i] = std::lerp(history[read], frame[i], wet);
        if (++read == history.size()) read = 0;
    }
    previous = percent;
}

void CAecApoMFX::ProcessCaptureFrame(const float *frameData, UINT64 captureFrameQpc)
{
    if (frameData == nullptr || m_frameSize == 0 || m_captureFrameScratch.size() < m_frameSize)
    {
        return;
    }

    const auto settings = m_settings.Load();
    std::copy_n(frameData, m_frameSize, m_captureFrameScratch.data());
    // Keep both adaptive processors current even at zero mix. Re-enabling a frozen
    // processor would replay buffered audio and use a stale echo estimate.
    m_echoMix.SaveInput(m_captureFrameScratch);
    CancelEcho(captureFrameQpc);
    m_echoMix.Blend(m_captureFrameScratch, settings.EchoPercent());
    m_noiseMix.SaveInput(m_captureFrameScratch);
    const float speech = ProcessRnnoiseFrame(m_captureFrameScratch);
    const float reduction = MixNoise(settings, speech);
    m_voiceEnhancer.Process(m_captureFrameScratch.data(), m_frameSize, settings.voiceEnhancer != 0,
                            settings.gainHalfDb, settings.thresholdDb,
                            {settings.warmth, settings.lowMids, settings.presence, settings.air},
                            settings.deEssThresholdDb);
    if (auto *stats = m_stats.Active())
    {
        stats->applied.Store(settings);
        stats->noise.store({static_cast<uint8_t>(speech * 100.0f + 0.5f),
                            static_cast<uint8_t>(m_noiseMix.previous),
                            static_cast<uint8_t>(reduction + 0.5f),
                            static_cast<uint8_t>(settings.adaptive && settings.NoisePercent())},
                           std::memory_order_relaxed);
        ++stats->captureFrames;
    }
    m_outputFifo.Push(m_captureFrameScratch.data(), m_frameSize);
}

void CAecApoMFX::QueueCaptureSamples(const float *samples, size_t sampleCount, UINT64 firstSampleQpc)
{
    QueueAssembledFrames(
        samples,
        sampleCount,
        firstSampleQpc,
        m_frameSize,
        m_captureAssemblyScratch,
        m_captureAssemblyCount,
        m_captureAssemblyStartQpc,
        [this](size_t chunk)
        {
            return SamplesToQpcTicks(chunk, m_sampleRateHz);
        },
        [this](const float *frameData, UINT64 frameStartQpc)
        {
            ProcessCaptureFrame(frameData, frameStartQpc);
        });
}

void CAecApoMFX::PublishRenderReferenceFrame(const float *frameData, UINT64 frameStartQpc)
{
    auto *stats = m_stats.Active();
    if (stats) ++stats->renderFrames;
    const uint64_t frameId = m_renderReferenceWriteCounter.load(std::memory_order_relaxed);
    if (frameId - m_renderReferenceReadCounter.load(std::memory_order_acquire) >= m_renderReferenceSlotCount)
    {
        if (stats) ++stats->overflows;
        return;
    }

    const size_t slot = static_cast<size_t>(frameId % m_renderReferenceSlotCount);
    std::copy_n(frameData, m_frameSize, m_renderReferenceRing.data() + (slot * m_frameSize));
    m_renderReferenceQpc[slot] = frameStartQpc;
    m_renderReferenceWriteCounter.store(frameId + 1, std::memory_order_release);
}

void CAecApoMFX::QueueRenderReferenceSamples(const float *samples, size_t sampleCount, UINT64 firstSampleQpc)
{
    QueueAssembledFrames(
        samples,
        sampleCount,
        firstSampleQpc,
        m_frameSize,
        m_renderAssemblyScratch,
        m_renderAssemblyCount,
        m_renderAssemblyStartQpc,
        [this](size_t chunk)
        {
            return SamplesToQpcTicks(chunk, m_sampleRateHz);
        },
        [this](const float *frameData, UINT64 frameStartQpc)
        {
            PublishRenderReferenceFrame(frameData, frameStartQpc);
        });
}

CAecApoMFX::ReferenceLookupStatus CAecApoMFX::TryGetRenderReferenceFrame(UINT64 captureQpc,
                                                                         float *outFrame,
                                                                         size_t frameSize)
{
    const uint64_t read = m_renderReferenceReadCounter.load(std::memory_order_relaxed);
    const uint64_t end = m_renderReferenceWriteCounter.load(std::memory_order_acquire);
    // Acquire the discontinuity boundary after publication so the snapshot
    // cannot combine packets from opposite sides of a playback gap.
    const uint64_t first = (std::max)(read, m_renderReferenceValidFrom.load(std::memory_order_acquire));
    if (first >= end)
    {
        m_renderReferenceReadCounter.store(end, std::memory_order_release);
        return ReferenceLookupStatus::kNoReference;
    }

    // Aim half a frame past capture start to keep the echo causal.
    // Once we reach that timestamp, later packets cannot be a better match.
    const UINT64 target = captureQpc + SamplesToQpcTicks(frameSize, m_sampleRateHz) / 2;
    const UINT64 tolerance = m_qpcTicksPerSecond * kRenderReferenceToleranceMs / 1000;
    uint64_t best = end;
    UINT64 bestDelta = (std::numeric_limits<UINT64>::max)();
    uint64_t discardBefore = first;
    if (captureQpc == 0 || !m_qpcTicksPerSecond)
    {
        best = end - 1;
    }
    else
    {
        for (uint64_t id = first; id < end; ++id)
        {
            const UINT64 stamp = m_renderReferenceQpc[id % m_renderReferenceSlotCount];
            const UINT64 delta = QpcDistance(stamp, target);
            if (stamp != 0 && delta <= tolerance && delta < bestDelta)
            {
                best = id;
                bestDelta = delta;
            }
            if (stamp >= target)
            {
                break;
            }
            discardBefore = id + 1;
        }
    }

    if (best == end)
    {
        m_renderReferenceReadCounter.store(discardBefore, std::memory_order_release);
        return ReferenceLookupStatus::kOutOfWindow;
    }

    const size_t slot = static_cast<size_t>(best % m_renderReferenceSlotCount);
    std::copy_n(m_renderReferenceRing.data() + (slot * frameSize), frameSize, outFrame);
    // Retire the selected frame only after copying. No frame is used twice.
    m_renderReferenceReadCounter.store(best + 1, std::memory_order_release);
    return ReferenceLookupStatus::kMatched;
}

void CAecApoMFX::CancelEcho(UINT64 captureQpc)
{
    auto *stats = m_stats.Active();
    switch (TryGetRenderReferenceFrame(captureQpc, m_renderFrameScratch.data(), m_frameSize))
    {
    case ReferenceLookupStatus::kMatched:
        if (stats) ++stats->matched;
        break;
    case ReferenceLookupStatus::kNoReference:
        if (stats) ++stats->missing;
        std::fill(m_renderFrameScratch.begin(), m_renderFrameScratch.end(), 0.0f);
        break;
    case ReferenceLookupStatus::kOutOfWindow:
        if (stats) ++stats->outOfWindow;
        std::fill(m_renderFrameScratch.begin(), m_renderFrameScratch.end(), 0.0f);
        break;
    }

    // Always feed one reference frame per microphone frame. AEC3 tracks the echo delay itself
    // and needs both streams to advance together, even while nothing is playing.
    m_aec3.Process(m_renderFrameScratch.data(), m_captureFrameScratch.data());
}

bool CAecApoMFX::PrepareRnnoiseInput(std::vector<float> &captureFrameScratch)
{
    const size_t frameSize = m_frameSize;
    if (m_rnnoiseInputScratch.size() < static_cast<size_t>(m_rnnoiseFrameSize) ||
        m_rnnoiseOutputScratch.size() < static_cast<size_t>(m_rnnoiseFrameSize))
    {
        return false;
    }

    if (m_rnnoiseResamplerIn && m_rnnoiseResamplerOut)
    {
        spx_uint32_t inLen = static_cast<spx_uint32_t>(frameSize);
        spx_uint32_t outLen = static_cast<spx_uint32_t>(m_rnnoiseFrameSize);
        speex_resampler_process_float(m_rnnoiseResamplerIn.get(),
                                      0,
                                      captureFrameScratch.data(),
                                      &inLen,
                                      m_rnnoiseInputScratch.data(),
                                      &outLen);
        if (outLen < static_cast<spx_uint32_t>(m_rnnoiseFrameSize))
        {
            std::fill(m_rnnoiseInputScratch.begin() + outLen, m_rnnoiseInputScratch.end(), 0.0f);
        }
        return true;
    }

    if (frameSize != static_cast<size_t>(m_rnnoiseFrameSize))
    {
        return false;
    }

    std::copy_n(captureFrameScratch.begin(), frameSize, m_rnnoiseInputScratch.begin());
    return true;
}

static void ScalePcm(std::vector<float> &samples, float gain)
{
    if (AudioSampleConverter::kUseAvx2)
    {
        AudioSampleConverter::SIMD::ScaleFloatArray_AVX2(samples.data(), samples.size(), gain);
    }
    else
    {
        for (float &sample : samples)
        {
            sample *= gain;
        }
    }
}

void CAecApoMFX::CopyRnnoiseOutputToCapture(std::vector<float> &captureFrameScratch)
{
    const size_t frameSize = m_frameSize;
    if (m_rnnoiseResamplerIn && m_rnnoiseResamplerOut)
    {
        spx_uint32_t inLen = static_cast<spx_uint32_t>(m_rnnoiseFrameSize);
        spx_uint32_t outLen = static_cast<spx_uint32_t>(frameSize);
        speex_resampler_process_float(m_rnnoiseResamplerOut.get(),
                                      0,
                                      m_rnnoiseOutputScratch.data(),
                                      &inLen,
                                      captureFrameScratch.data(),
                                      &outLen);
        if (outLen < static_cast<spx_uint32_t>(frameSize))
        {
            std::fill(captureFrameScratch.begin() + outLen, captureFrameScratch.end(), 0.0f);
        }
    }
    else
    {
        std::copy_n(m_rnnoiseOutputScratch.begin(), frameSize, captureFrameScratch.begin());
    }
}

float CAecApoMFX::ProcessRnnoiseFrame(std::vector<float> &captureFrameScratch)
{
    if (!m_rnnoiseState || m_rnnoiseFrameSize <= 0 || !PrepareRnnoiseInput(captureFrameScratch))
        return 0.0f;

    ScalePcm(m_rnnoiseInputScratch, kRnnoisePcmScale);
    const float speech = rnnoise_process_frame(m_rnnoiseState.get(), m_rnnoiseOutputScratch.data(),
                                               m_rnnoiseInputScratch.data());
    ScalePcm(m_rnnoiseOutputScratch, kRnnoisePcmInvScale);
    CopyRnnoiseOutputToCapture(captureFrameScratch);
    return std::isfinite(speech) ? std::clamp(speech, 0.0f, 1.0f) : 0.0f;
}

float CAecApoMFX::MixNoise(const AecSettings::Values &settings, float speechProbability)
{
    int mix = settings.NoisePercent();
    float reduction = 0.0f;
    if (settings.adaptive && mix)
    {
        // A lower closing threshold keeps borderline speech from toggling every 10 ms.
        const int threshold = settings.speechThreshold - (m_speechActive ? 5 : 0);
        m_speechActive = speechProbability * 100.0f >= threshold;
        const int hold = settings.holdFrames;
        const int fade = settings.fadeFrames;
        m_quietFrames = m_speechActive ? 0 : (std::min)(m_quietFrames + 1, AecSettings::kMaxPauseFrames);
        const int elapsed = std::clamp(m_quietFrames - hold, 0, fade);
        const float pause = static_cast<float>(elapsed) / static_cast<float>(fade);
        const int speechMix = settings.SpeechMix();
        mix = speechMix + ((mix - speechMix) * elapsed + fade / 2) / fade;
        reduction = settings.pauseReductionDb * pause;
    }
    else
    {
        m_speechActive = false;
        m_quietFrames = AecSettings::kMaxPauseFrames;
    }

    // Both paths are delay-aligned. Ramp the mix and the extra pause attenuation
    // over the frame, including when a live edit disables adaptive suppression.
    m_noiseMix.Blend(m_captureFrameScratch, mix);
    if (reduction > 0.0f || m_pauseGain != 1.0f)
    {
        const float gain = std::pow(10.0f, -reduction / 20.0f);
        const float step = (gain - m_pauseGain) / static_cast<float>(m_frameSize);
        for (size_t i = 0; i < m_frameSize; ++i)
            m_captureFrameScratch[i] *= m_pauseGain + step * static_cast<float>(i + 1);
        m_pauseGain = gain;
    }
    return reduction;
}

//
// ValidateAndSetupFormats - Validate and setup input/output formats
//
HRESULT CAecApoMFX::ValidateAndSetupFormats(
    APO_CONNECTION_DESCRIPTOR **ppInputConnections,
    APO_CONNECTION_DESCRIPTOR **ppOutputConnections)
{
    UNCOMPRESSEDAUDIOFORMAT input = {};
    UNCOMPRESSEDAUDIOFORMAT output = {};
    HRESULT hr = ppInputConnections[0]->pFormat->GetUncompressedAudioFormat(&input);
    if (FAILED(hr))
    {
        return hr;
    }
    hr = ppOutputConnections[0]->pFormat->GetUncompressedAudioFormat(&output);
    if (FAILED(hr))
    {
        return hr;
    }

    m_inputSamplesPerFrame = input.dwSamplesPerFrame;
    m_u32SamplesPerFrame = output.dwSamplesPerFrame;
    m_inputSampleFormat = GetAecSampleFormat(input);
    m_outputSampleFormat = GetAecSampleFormat(output);
    if (m_inputSampleFormat == AecSampleFormat::kUnknown || m_outputSampleFormat == AecSampleFormat::kUnknown ||
        m_inputSamplesPerFrame == 0 || m_inputSamplesPerFrame > kMaxInputChannels ||
        input.fFramesPerSecond != output.fFramesPerSecond ||
        input.dwValidBitsPerSample != output.dwValidBitsPerSample)
    {
        return APOERR_INVALID_CONNECTION_FORMAT;
    }

    if (m_audioSignalProcessingMode == AUDIO_SIGNALPROCESSINGMODE_RAW)
    {
        if (m_inputSampleFormat != m_outputSampleFormat || m_inputSamplesPerFrame != m_u32SamplesPerFrame ||
            input.dwChannelMask != output.dwChannelMask)
        {
            return APOERR_INVALID_CONNECTION_FORMAT;
        }
        m_sampleRateHz = static_cast<int>(input.fFramesPerSecond);
        return S_OK;
    }

    if (m_u32SamplesPerFrame != 1 || !IsSupportedAecSampleRate(input.fFramesPerSecond))
    {
        return APOERR_INVALID_CONNECTION_FORMAT;
    }

    m_sampleRateHz = GetClosestSupportedSampleRate(input.fFramesPerSecond);
    m_frameSize = static_cast<size_t>(m_sampleRateHz / kFrameDurationDivisor);
    return S_OK;
}

//
// InitializeProcessingBuffers - Initialize FIFOs and pre-allocate buffers
//
void CAecApoMFX::InitializeProcessingBuffers(UINT32 maxCaptureFrames)
{
    m_captureScratch.assign(maxCaptureFrames, 0.0f);
    m_outputScratch.assign(maxCaptureFrames, 0.0f);
    m_renderScratch.assign(m_maxRenderFrames, 0.0f);
    m_captureFrameScratch.assign(m_frameSize, 0.0f);
    m_renderFrameScratch.assign(m_frameSize, 0.0f);
    m_renderAssemblyScratch.assign(m_frameSize, 0.0f);
    m_captureAssemblyScratch.assign(m_frameSize, 0.0f);
    m_captureAssemblyCount = 0;
    m_captureAssemblyStartQpc = 0;

    // Until the first complete frame is available, emit silence. A callback can
    // enqueue its entire input before draining output, on top of that fixed delay.
    m_outputFifo.Init(maxCaptureFrames + m_frameSize);
    m_outputFifo.Push(m_captureFrameScratch.data(), m_frameSize);

    LARGE_INTEGER qpcFrequency = {};
    QueryPerformanceFrequency(&qpcFrequency);
    m_qpcTicksPerSecond = static_cast<UINT64>(qpcFrequency.QuadPart);

    // Keep the lookup window plus one full render callback, including any
    // partial frame carried over from the previous callback.
    size_t maxResampled = 0;
    if (m_hasAuxiliaryInput)
    {
        maxResampled = (static_cast<size_t>(m_maxRenderFrames) * m_sampleRateHz + m_renderSampleRateHz - 1) /
                       m_renderSampleRateHz;
    }
    m_renderResampledScratch.assign(m_renderSampleRateHz != m_sampleRateHz ? maxResampled : 0, 0.0f);
    m_renderReferenceSlotCount = kRenderReferenceToleranceMs * kFrameDurationDivisor / 1000 +
                                 (maxResampled + m_frameSize - 1) / m_frameSize;
    m_renderReferenceRing.assign(m_renderReferenceSlotCount * m_frameSize, 0.0f);
    m_renderReferenceQpc.assign(m_renderReferenceSlotCount, 0);
    ResetRenderReferenceState();
}

//
// InitializeRenderReferenceProcessors - Initialize render-to-capture resampling
//
void CAecApoMFX::InitializeRenderReferenceProcessors()
{
    m_renderResampler.reset();
    m_renderResamplerLatencyQpc = 0;
    ResetRenderReferenceState();

    if (m_renderSampleRateHz <= 0 || m_sampleRateHz <= 0 || m_renderSampleRateHz == m_sampleRateHz)
    {
        return;
    }

    m_renderResampler = CreateSpeexFloatResampler(m_renderSampleRateHz, m_sampleRateHz, kRenderReferenceResamplerQuality);
    if (m_renderResampler)
    {
        m_renderResamplerLatencyQpc = SamplesToQpcTicks(
            static_cast<size_t>(speex_resampler_get_output_latency(m_renderResampler.get())),
            m_sampleRateHz);
    }
}

//
// InitializeRnnoiseProcessors - Initialize RNNoise denoising and resamplers
//
void CAecApoMFX::InitializeRnnoiseProcessors()
{
    m_rnnoiseState.reset();
    m_rnnoiseResamplerIn.reset();
    m_rnnoiseResamplerOut.reset();
    m_rnnoiseFrameSize = rnnoise_get_frame_size();
    if (m_rnnoiseFrameSize <= 0)
    {
        return;
    }

    m_rnnoiseState.reset(rnnoise_create(nullptr));
    m_rnnoiseInputScratch.assign(m_rnnoiseFrameSize, 0.0f);
    m_rnnoiseOutputScratch.assign(m_rnnoiseFrameSize, 0.0f);

    if (m_sampleRateHz == kRnnoiseSampleRateHz)
    {
        return;
    }

    m_rnnoiseResamplerIn = CreateSpeexFloatResampler(m_sampleRateHz, kRnnoiseSampleRateHz, kVoiceResamplerQuality);
    m_rnnoiseResamplerOut = CreateSpeexFloatResampler(kRnnoiseSampleRateHz, m_sampleRateHz, kVoiceResamplerQuality);
    if (!m_rnnoiseResamplerIn || !m_rnnoiseResamplerOut)
    {
        m_rnnoiseResamplerIn.reset();
        m_rnnoiseResamplerOut.reset();
    }
}

bool CAecApoMFX::HasRealtimeScratchCapacity(UINT32 frames) const
{
    const size_t frameCount = frames;
    return frameCount <= m_captureScratch.size() &&
           frameCount <= m_outputScratch.size();
}

void CAecApoMFX::WriteSilentOutput(APO_CONNECTION_PROPERTY *outputConnection, void *outputBuffer, UINT32 frames) const
{
    const UINT32 outputBytesPerSample = GetBytesPerSample(m_outputSampleFormat);
    if (outputBuffer != nullptr && outputBytesPerSample != 0)
    {
        ZeroMemory(outputBuffer, static_cast<SIZE_T>(frames) * m_u32SamplesPerFrame * outputBytesPerSample);
    }

    outputConnection->u32ValidFrameCount = frames;
    outputConnection->u32BufferFlags = BUFFER_SILENT;
}

APO_BUFFER_FLAGS CAecApoMFX::WriteProcessedOutput(void *outputBuffer,
                                                   UINT32 frames,
                                                   UINT64 inputQpc)
{
    QueueCaptureSamples(m_captureScratch.data(), frames, inputQpc);
    const size_t produced = m_outputFifo.Pop(m_outputScratch.data(), frames);
    if (produced < frames)
    {
        if (auto *stats = m_stats.Active()) ++stats->underruns;
        std::fill(m_outputScratch.begin() + produced, m_outputScratch.begin() + frames, 0.0f);
    }

    WriteMonoSamples(outputBuffer,
                     m_outputSampleFormat,
                     frames,
                     m_u32SamplesPerFrame,
                     m_outputScratch.data());
    return produced ? BUFFER_VALID : BUFFER_SILENT;
}

#pragma AVRT_CODE_BEGIN
//-------------------------------------------------------------------------
// Description:
//
//  Do the actual processing of data.
//
// Parameters:
//
//      u32NumInputConnections      - [in] number of input connections
//      ppInputConnections          - [in] pointer to list of input APO_CONNECTION_PROPERTY pointers
//      u32NumOutputConnections      - [in] number of output connections
//      ppOutputConnections         - [in] pointer to list of output APO_CONNECTION_PROPERTY pointers
//
// Return values:
//
//      void
//
// Remarks:
//
//  This function processes data in a manner dependent on the implementing
//  object.  This routine can not fail and can not block, or call any other
//  routine that blocks, or touch pageable memory.
//
STDMETHODIMP_(void)
CAecApoMFX::APOProcess(
    UINT32 u32NumInputConnections,
    APO_CONNECTION_PROPERTY **ppInputConnections,
    UINT32 u32NumOutputConnections,
    APO_CONNECTION_PROPERTY **ppOutputConnections)
{
    AecCallbackTimer timer(m_stats.Active());
    UNREFERENCED_PARAMETER(u32NumInputConnections);
    UNREFERENCED_PARAMETER(u32NumOutputConnections);

    ATLASSERT(m_bIsLocked);

    // assert that the number of input and output connections fits our registration properties
    ATLASSERT(m_pRegProperties->u32MinInputConnections <= u32NumInputConnections);
    ATLASSERT(m_pRegProperties->u32MaxInputConnections >= u32NumInputConnections);
    ATLASSERT(m_pRegProperties->u32MinOutputConnections <= u32NumOutputConnections);
    ATLASSERT(m_pRegProperties->u32MaxOutputConnections >= u32NumOutputConnections);

    const APO_CONNECTION_PROPERTY *inputConnection = ppInputConnections[0];
    APO_CONNECTION_PROPERTY *outputConnection = ppOutputConnections[0];

    ATLASSERT(inputConnection->u32Signature == APO_CONNECTION_PROPERTY_V2_SIGNATURE);
    ATLASSERT(outputConnection->u32Signature == APO_CONNECTION_PROPERTY_V2_SIGNATURE);

    const APO_CONNECTION_PROPERTY_V2 *inputConnectionV2 =
        (inputConnection->u32Signature == APO_CONNECTION_PROPERTY_V2_SIGNATURE)
            ? reinterpret_cast<const APO_CONNECTION_PROPERTY_V2 *>(inputConnection)
            : nullptr;

    // check APO_BUFFER_FLAGS.
    switch (inputConnection->u32BufferFlags)
    {
    case BUFFER_INVALID:
    {
        ATLASSERT(false); // invalid flag - should never occur.  don't do anything.
        break;
    }
    case BUFFER_VALID:
    case BUFFER_SILENT:
    {
        const void *inputBuffer = reinterpret_cast<const void *>(inputConnection->pBuffer);
        void *outputBuffer = reinterpret_cast<void *>(outputConnection->pBuffer);

        const UINT32 frames = inputConnection->u32ValidFrameCount;
        const bool inputSilent = (inputConnection->u32BufferFlags == BUFFER_SILENT);
        const UINT64 inputQpc = (inputConnectionV2 != nullptr) ? inputConnectionV2->u64QPCTime : 0;
        if (m_audioSignalProcessingMode == AUDIO_SIGNALPROCESSINGMODE_RAW)
        {
            if (inputSilent)
            {
                WriteSilentOutput(outputConnection, outputBuffer, frames);
            }
            else
            {
                const size_t bytes = static_cast<size_t>(frames) * m_inputSamplesPerFrame * GetBytesPerSample(m_inputSampleFormat);
                if (bytes != 0 && inputBuffer != outputBuffer)
                {
                    std::memcpy(outputBuffer, inputBuffer, bytes);
                }
                outputConnection->u32ValidFrameCount = frames;
                outputConnection->u32BufferFlags = BUFFER_VALID;
            }
            break;
        }

        if (!HasRealtimeScratchCapacity(frames))
        {
            WriteSilentOutput(outputConnection, outputBuffer, frames);
            break;
        }

        ExtractMonoSamples(inputBuffer,
                           m_inputSampleFormat,
                           frames,
                           m_inputSamplesPerFrame,
                           false,
                           inputSilent,
                           m_captureScratch.data());

        outputConnection->u32ValidFrameCount = frames;
        outputConnection->u32BufferFlags = WriteProcessedOutput(outputBuffer, frames, inputQpc);

        break;
    }
    default:
    {
        ATLASSERT(false); // invalid flag - should never occur
        break;
    }
    } // switch

} // APOProcess
#pragma AVRT_CODE_END

//-------------------------------------------------------------------------
// Description:
//
// Parameters:
//
//      pTime                       - [out] hundreds-of-nanoseconds
//
// Return values:
//
//      S_OK on success, a failure code on failure
STDMETHODIMP CAecApoMFX::GetLatency(HNSTIME *pTime)
{
    ASSERT_NONREALTIME();
    HRESULT hr = S_OK;

    IF_TRUE_ACTION_JUMP(pTime == nullptr, hr = E_POINTER, Exit);

    *pTime = m_latency;

Exit:
    return hr;
}

//-------------------------------------------------------------------------
// Description:
//
//  Verifies that the APO is ready to process and locks its state if so.
//
// Parameters:
//
//      u32NumInputConnections - [in] number of input connections attached to this APO
//      ppInputConnections - [in] connection descriptor of each input connection attached to this APO
//      u32NumOutputConnections - [in] number of output connections attached to this APO
//      ppOutputConnections - [in] connection descriptor of each output connection attached to this APO
//
// Return values:
//
//      S_OK                                Object is locked and ready to process.
//      E_POINTER                           Invalid pointer passed to function.
//      APOERR_INVALID_CONNECTION_FORMAT    Invalid connection format.
//      APOERR_NUM_CONNECTIONS_INVALID      Number of input or output connections is not valid on
//                                          this APO.
STDMETHODIMP CAecApoMFX::LockForProcess(UINT32 u32NumInputConnections,
                                        APO_CONNECTION_DESCRIPTOR **ppInputConnections,
                                        UINT32 u32NumOutputConnections, APO_CONNECTION_DESCRIPTOR **ppOutputConnections)
{
    ASSERT_NONREALTIME();
    if (m_bIsLocked)
    {
        return APOERR_APO_LOCKED;
    }
    if (u32NumInputConnections != 1 || u32NumOutputConnections != 1)
    {
        return APOERR_NUM_CONNECTIONS_INVALID;
    }
    if (!ppInputConnections || !ppOutputConnections || !ppInputConnections[0] || !ppOutputConnections[0] ||
        !ppInputConnections[0]->pFormat || !ppOutputConnections[0]->pFormat)
    {
        return E_POINTER;
    }
    if (ppOutputConnections[0]->u32MaxFrameCount < ppInputConnections[0]->u32MaxFrameCount)
    {
        return APOERR_INVALID_OUTPUT_MAXFRAMECOUNT;
    }

    HRESULT hr = ValidateAndSetupFormats(ppInputConnections, ppOutputConnections);
    if (FAILED(hr))
    {
        return hr;
    }

    m_latency = 0;
    if (m_audioSignalProcessingMode != AUDIO_SIGNALPROCESSINGMODE_RAW)
    {
        InitializeProcessingBuffers(ppInputConnections[0]->u32MaxFrameCount);
        m_aec3.Initialize(m_sampleRateHz);
        InitializeRenderReferenceProcessors();
        InitializeRnnoiseProcessors();
        if (!m_rnnoiseState ||
            (m_hasAuxiliaryInput && m_renderSampleRateHz != m_sampleRateHz && !m_renderResampler) ||
            (m_sampleRateHz != kRnnoiseSampleRateHz && (!m_rnnoiseResamplerIn || !m_rnnoiseResamplerOut)))
        {
            return E_OUTOFMEMORY;
        }
        const auto settings = m_settings.Load();
        m_voiceEnhancer.Initialize(m_sampleRateHz, settings.voiceEnhancer != 0);

        // One frame of FIFO priming, AEC3, and RNNoise's overlap and delayed spectrum.
        // Both resampler latencies below are in microphone samples.
        const size_t echoDelay = Aec3::LatencySamples(m_sampleRateHz);
        size_t noiseDelay = 2 * m_frameSize;
        if (m_rnnoiseResamplerIn && m_rnnoiseResamplerOut)
        {
            noiseDelay += speex_resampler_get_input_latency(m_rnnoiseResamplerIn.get());
            noiseDelay += speex_resampler_get_output_latency(m_rnnoiseResamplerOut.get());
        }
        m_echoMix.Initialize(echoDelay, m_frameSize, settings.EchoPercent());
        m_noiseMix.Initialize(noiseDelay, m_frameSize, settings.NoisePercent());
        m_speechActive = false;
        m_quietFrames = AecSettings::kMaxPauseFrames;
        m_pauseGain = 1.0f;
        const UINT64 latencySamples = m_frameSize + echoDelay + noiseDelay;
        m_latency = static_cast<HNSTIME>((latencySamples * HNS_PER_SECOND + m_sampleRateHz / 2) / m_sampleRateHz);
    }

    hr = CBaseAudioProcessingObject::LockForProcess(u32NumInputConnections, ppInputConnections,
                                                   u32NumOutputConnections, ppOutputConnections);
    if (SUCCEEDED(hr))
    {
        CComCritSecLock<CComAutoCriticalSection> lock(m_effectsLock);
        m_processing = true;
        if (m_settings.Load().diagnostics)
            m_stats.Enable(true, m_audioSignalProcessingMode, m_sampleRateHz, m_renderSampleRateHz, m_hasAuxiliaryInput);
    }
    return hr;
}

STDMETHODIMP CAecApoMFX::UnlockForProcess()
{
    const HRESULT hr = CBaseAudioProcessingObject::UnlockForProcess();
    if (SUCCEEDED(hr))
    {
        CComCritSecLock<CComAutoCriticalSection> lock(m_effectsLock);
        m_processing = false;
        m_stats.Stop();
    }
    return hr;
}

// The method that this long comment refers to is "Initialize()"
//-------------------------------------------------------------------------
// Description:
//
//  Generic initialization routine for APOs.
//
// Parameters:
//
//     cbDataSize - [in] the size in bytes of the initialization data.
//     pbyData - [in] initialization data specific to this APO
//
// Return values:
//
//     S_OK                         Successful completion.
//     E_POINTER                    Invalid pointer passed to this function.
//     E_INVALIDARG                 Invalid argument
//     AEERR_ALREADY_INITIALIZED    APO is already initialized
//
// Remarks:
//
//  This method initializes the APO.  The data is variable length and
//  should have the form of:
//
//    struct MyAPOInitializationData
//    {
//        APOInitBaseStruct APOInit;
//        ... // add additional fields here
//    };
//
//  If the APO needs no initialization or needs no data to initialize
//  itself, it is valid to pass nullptr as the pbyData parameter and 0 as
//  the cbDataSize parameter.
//
//  As part of designing an APO, decide which parameters should be
//  immutable (set once during initialization) and which mutable (changeable
//  during the lifetime of the APO instance).  Immutable parameters must
//  only be specifiable in the Initialize call; mutable parameters must be
//  settable via methods on whichever parameter control interface(s) your
//  APO provides. Mutable values should either be set in the initialize
//  method (if they are required for proper operation of the APO prior to
//  LockForProcess) or default to reasonable values upon initialize and not
//  be required to be set before LockForProcess.
//
//  Within the mutable parameters, you must also decide which can be changed
//  while the APO is locked for processing and which cannot.
//
//  All parameters should be considered immutable as a first choice, unless
//  there is a specific scenario which requires them to be mutable; similarly,
//  no mutable parameters should be changeable while the APO is locked, unless
//  a specific scenario requires them to be.  Following this guideline will
//  simplify the APO's state diagram and implementation and prevent certain
//  types of bug.
//
//  If a parameter changes the APOs latency or MaxXXXFrames values, it must be
//  immutable.
//
//  The default version of this function uses no initialization data, but does verify
//  the passed parameters and set the m_bIsInitialized member to true.
//
//  Note: This method may not be called from a real-time processing thread.
//

HRESULT CAecApoMFX::Initialize(UINT32 cbDataSize, BYTE *pbyData)
{
    HRESULT hr = S_OK;

    IF_TRUE_ACTION_JUMP(m_bIsInitialized, hr = APOERR_ALREADY_INITIALIZED, Exit);
    IF_TRUE_ACTION_JUMP(((pbyData == nullptr) && (cbDataSize != 0)), hr = E_INVALIDARG, Exit);
    IF_TRUE_ACTION_JUMP(((pbyData != nullptr) && (cbDataSize == 0)), hr = E_INVALIDARG, Exit);

    if (cbDataSize == sizeof(APOInitSystemEffects3))
    {
        //
        // pbyData contains APOInitSystemEffects3 structure describing the microphone endpoint
        //
        APOInitSystemEffects3 *papoSysFxInit3 = reinterpret_cast<APOInitSystemEffects3 *>(pbyData);

        m_audioSignalProcessingMode = papoSysFxInit3->AudioProcessingMode;

        IF_TRUE_ACTION_JUMP(papoSysFxInit3->pDeviceCollection == nullptr, hr = E_INVALIDARG, Exit);
        // Get the endpoint on which this APO has been created. It is the last device in the device collection.
        UINT32 numDevices;
        hr = papoSysFxInit3->pDeviceCollection->GetCount(&numDevices);
        IF_FAILED_JUMP(hr, Exit);
        IF_TRUE_ACTION_JUMP(numDevices <= 0, hr = E_INVALIDARG, Exit);

        CComPtr<IMMDevice> captureDevice;
        hr = papoSysFxInit3->pDeviceCollection->Item(numDevices - 1, &captureDevice);
        IF_FAILED_JUMP(hr, Exit);

        m_stats.SetEndpoint(captureDevice);
        if (m_audioSignalProcessingMode != AUDIO_SIGNALPROCESSINGMODE_RAW)
        {
            if (!papoSysFxInit3->InitializeForDiscoveryOnly) m_captureDevice = captureDevice;
            CComPtr<IAudioSystemEffectsPropertyStore> effects;
            if (SUCCEEDED(AecSettings::Open(captureDevice, &effects)))
            {
                // Missing settings must not prevent capture on directly attached endpoints.
                AecSettings::Values values;
                AecSettings::Load(effects, m_defaults, values);
                m_settings.Store(values);
            }
        }
        m_bIsInitialized = true;
    }
    else if (cbDataSize == sizeof(APOInitSystemEffects2))
    {
        //
        // pbyData contains APOInitSystemEffects2 structure describing the microphone endpoint
        //
        APOInitSystemEffects2 *papoSysFxInit2 = reinterpret_cast<APOInitSystemEffects2 *>(pbyData);

        m_audioSignalProcessingMode = papoSysFxInit2->AudioProcessingMode;

        m_bIsInitialized = true;
    }
    else
    {
        hr = E_INVALIDARG;
    }

Exit:
    return hr;
}

//-------------------------------------------------------------------------
// Description:
//
//
//
// Parameters:
//
//
//
// Return values:
//
//
//
// Remarks:
//
//
STDMETHODIMP CAecApoMFX::GetEffectsList(_Outptr_result_buffer_maybenull_(*pcEffects) LPGUID *ppEffectsIds, _Out_ UINT *pcEffects, _In_ HANDLE Event)
{
    if (ppEffectsIds == nullptr || pcEffects == nullptr)
    {
        return E_POINTER;
    }

    *ppEffectsIds = nullptr;
    *pcEffects = 0;

    if (m_audioSignalProcessingMode != AUDIO_SIGNALPROCESSINGMODE_RAW)
    {
        CComCritSecLock<CComAutoCriticalSection> lock(m_effectsLock);
        HRESULT hr = StoreEffectsEvent(Event, m_effectsEvent);
        if (FAILED(hr)) return hr;
        const auto effects = DescribeEffects(m_settings.Load());
        std::array<GUID, effects.size()> active;
        UINT count = 0;
        for (const auto &effect : effects)
        {
            if (effect.state == AUDIO_SYSTEMEFFECT_STATE_ON) active[count++] = effect.id;
        }
        return CopyEffects(active.data(), count, ppEffectsIds, pcEffects);
    }

    return S_OK;
}

STDMETHODIMP CAecApoMFX::GetControllableSystemEffectsList(_Outptr_result_buffer_maybenull_(*numEffects) AUDIO_SYSTEMEFFECT **effects, _Out_ UINT *numEffects, _In_opt_ HANDLE event)
{
    if (effects == nullptr || numEffects == nullptr)
    {
        return E_POINTER;
    }

    *effects = nullptr;
    *numEffects = 0;

    if (m_audioSignalProcessingMode != AUDIO_SIGNALPROCESSINGMODE_RAW)
    {
        CComCritSecLock<CComAutoCriticalSection> lock(m_effectsLock);
        HRESULT hr = StoreEffectsEvent(event, m_controllableEvent);
        if (FAILED(hr)) return hr;
        const auto list = DescribeEffects(m_settings.Load());
        return CopyEffects(list.data(), static_cast<UINT>(list.size()), effects, numEffects);
    }

    return S_OK;
}

// RAW is a byte-for-byte path, including the channel layout. When one side
// has already been negotiated the only valid suggestion is that same format.
static HRESULT NegotiateRawFormat(IAudioMediaType *other,
                                  IAudioMediaType *requested,
                                  IAudioMediaType **supported)
{
    IAudioMediaType *candidate = other ? other : requested;
    UNCOMPRESSEDAUDIOFORMAT raw = {};
    if (FAILED(candidate->GetUncompressedAudioFormat(&raw)) ||
        GetAecSampleFormat(raw) == AecSampleFormat::kUnknown ||
        raw.dwSamplesPerFrame == 0 || raw.dwSamplesPerFrame > kMaxInputChannels)
    {
        return APOERR_FORMAT_NOT_SUPPORTED;
    }
    candidate->AddRef();
    *supported = candidate;
    UNCOMPRESSEDAUDIOFORMAT format = {};
    if (other && (FAILED(requested->GetUncompressedAudioFormat(&format)) ||
                  GetAecSampleFormat(format) != GetAecSampleFormat(raw) ||
                  format.fFramesPerSecond != raw.fFramesPerSecond ||
                  format.dwSamplesPerFrame != raw.dwSamplesPerFrame ||
                  format.dwChannelMask != raw.dwChannelMask))
    {
        return S_FALSE;
    }
    return S_OK;
}

// Unified format validation function
static HRESULT IsFormatSupportedForAec(
    IAudioMediaType *pMediaType,
    BOOL *pSupported,
    bool requireMono,
    UINT32 maxChannels = kMaxInputChannels)
{
    ASSERT_NONREALTIME();

    HRESULT hr = S_OK;
    UNCOMPRESSEDAUDIOFORMAT format = {};

    IF_TRUE_ACTION_JUMP((pMediaType == nullptr || pSupported == nullptr), hr = E_INVALIDARG, exit);
    hr = pMediaType->GetUncompressedAudioFormat(&format);
    IF_FAILED_JUMP(hr, exit);

    {
        const AecSampleFormat sampleFormat = GetAecSampleFormat(format);
        const bool formatValid = sampleFormat != AecSampleFormat::kUnknown &&
                                 IsSupportedAecSampleRate(format.fFramesPerSecond);
        const bool channelCountValid = requireMono
                                           ? format.dwSamplesPerFrame == 1
                                           : format.dwSamplesPerFrame > 0 &&
                                                 format.dwSamplesPerFrame <= maxChannels;

        *pSupported = formatValid && channelCountValid;
    }

exit:
    return hr;
}

HRESULT IsInputFormatSupportedForAec(IAudioMediaType *pMediaType, BOOL *pSupported)
{
    return IsFormatSupportedForAec(pMediaType, pSupported, false, kMaxInputChannels);
}

HRESULT IsOutputFormatSupportedForAec(IAudioMediaType *pMediaType, BOOL *pSupported)
{
    return IsFormatSupportedForAec(pMediaType, pSupported, true);
}

HRESULT
CreatePreferredInputMediaType(IAudioMediaType **ppMediaType,
                              UINT32 requestedInputChannelCount,
                              float requestedSampleRate,
                              AecSampleFormat requestedFormat)
{
    ASSERT_NONREALTIME();

    UINT32 channelCount = 1;

    // Match the channel count of the input if it is less than 16
    if (requestedInputChannelCount > 0 && requestedInputChannelCount <= kMaxInputChannels)
    {
        channelCount = requestedInputChannelCount;
    }

    UNCOMPRESSEDAUDIOFORMAT format =
        CreatePreferredUncompressedFormat(channelCount, requestedSampleRate, requestedFormat);
    return CreateAudioMediaTypeFromUncompressedAudioFormat(&format, ppMediaType);
}

HRESULT
CreatePreferredOutputMediaType(IAudioMediaType **ppMediaType,
                               float requestedSampleRate,
                               AecSampleFormat requestedFormat)
{
    ASSERT_NONREALTIME();

    UNCOMPRESSEDAUDIOFORMAT format =
        CreatePreferredUncompressedFormat(1, requestedSampleRate, requestedFormat);
    return CreateAudioMediaTypeFromUncompressedAudioFormat(&format, ppMediaType);
}

static HRESULT CreatePreferredInputMediaTypeForRequest(IAudioMediaType *requestedInputFormat,
                                                       IAudioMediaType **supportedInputFormat)
{
    const RequestedFormatInfo requestedInfo = GetRequestedFormatInfo(requestedInputFormat);
    return CreatePreferredInputMediaType(supportedInputFormat,
                                         requestedInfo.channelCount,
                                         requestedInfo.sampleRate,
                                         requestedInfo.sampleFormat);
}

// The main connections must agree on rate and valid bits. The auxiliary
// input is negotiated separately and can use a different render rate.
static HRESULT NegotiateMainFormat(IAudioMediaType *other, IAudioMediaType *requested,
                                   IAudioMediaType **supported, bool output)
{
    BOOL accepted = FALSE;
    HRESULT hr = IsFormatSupportedForAec(requested, &accepted, output);
    if (FAILED(hr)) return hr;
    const auto request = GetRequestedFormatInfo(requested);
    const auto fixed = other ? GetRequestedFormatInfo(other) : request;
    if (accepted && fixed.sampleRate == request.sampleRate &&
        GetValidBitsPerSample(fixed.sampleFormat) == GetValidBitsPerSample(request.sampleFormat))
    {
        requested->AddRef();
        *supported = requested;
        return S_OK;
    }

    hr = output ? CreatePreferredOutputMediaType(supported, fixed.sampleRate, fixed.sampleFormat)
                : CreatePreferredInputMediaType(supported, request.channelCount, fixed.sampleRate, fixed.sampleFormat);
    return FAILED(hr) ? hr : S_FALSE;
}

//-------------------------------------------------------------------------
// Description:
//
//
//
// Parameters:
//
//
//
// Return values:
//
//
//
// Remarks:
//
//
STDMETHODIMP CAecApoMFX::IsInputFormatSupported(IAudioMediaType *pOutputFormat, IAudioMediaType *pRequestedInputFormat, IAudioMediaType **ppSupportedInputFormat)
{
    ASSERT_NONREALTIME();
    HRESULT hResult = S_OK;
    BOOL bSupportedOut = FALSE;

    IF_TRUE_ACTION_JUMP((pRequestedInputFormat == nullptr) || (ppSupportedInputFormat == nullptr), hResult = E_POINTER, Exit);
    *ppSupportedInputFormat = nullptr;

    if (m_audioSignalProcessingMode == AUDIO_SIGNALPROCESSINGMODE_RAW)
    {
        return NegotiateRawFormat(pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat);
    }

    if (pOutputFormat)
    {
        // Is this a valid format that we support at the output?
        bSupportedOut = FALSE;
        hResult = IsOutputFormatSupportedForAec(pOutputFormat, &bSupportedOut);
        IF_FAILED_JUMP(hResult, Exit);
        if (!bSupportedOut)
        {
            return APOERR_FORMAT_NOT_SUPPORTED;
        }
    }

    return NegotiateMainFormat(pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat, false);

Exit:
    return hResult;
}

//-------------------------------------------------------------------------
// Description:
//
//
//
// Parameters:
//
//
//
// Return values:
//
//
//
// Remarks:
//
//
STDMETHODIMP CAecApoMFX::IsOutputFormatSupported(IAudioMediaType *pInputFormat, IAudioMediaType *pRequestedOutputFormat, IAudioMediaType **ppSupportedOutputFormat)
{
    ASSERT_NONREALTIME();
    HRESULT hResult = S_OK;
    BOOL bSupportedIn = FALSE;

    IF_TRUE_ACTION_JUMP((pRequestedOutputFormat == nullptr) || (ppSupportedOutputFormat == nullptr), hResult = E_POINTER, Exit);
    *ppSupportedOutputFormat = nullptr;
    if (m_audioSignalProcessingMode == AUDIO_SIGNALPROCESSINGMODE_RAW)
    {
        return NegotiateRawFormat(pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat);
    }

    if (pInputFormat != nullptr)
    {
        bSupportedIn = FALSE;
        hResult = IsInputFormatSupportedForAec(pInputFormat, &bSupportedIn);
        IF_FAILED_JUMP(hResult, Exit);
        if (!bSupportedIn)
        {
            return APOERR_FORMAT_NOT_SUPPORTED;
        }
    }

    return NegotiateMainFormat(pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat, true);

Exit:
    return hResult;
}

STDMETHODIMP
CAecApoMFX::AddAuxiliaryInput(
    DWORD dwInputId,
    UINT32 cbDataSize,
    BYTE *pbyData,
    APO_CONNECTION_DESCRIPTOR *pInputConnection)
{
    HRESULT hResult = S_OK;
    UNCOMPRESSEDAUDIOFORMAT renderFormat = {};
    BOOL bSupported = FALSE;

    ASSERT_NONREALTIME();

    IF_TRUE_ACTION_JUMP(m_bIsLocked, hResult = APOERR_APO_LOCKED, Exit);
    IF_TRUE_ACTION_JUMP(!m_bIsInitialized, hResult = APOERR_NOT_INITIALIZED, Exit);
    IF_TRUE_ACTION_JUMP(!pInputConnection || !pInputConnection->pFormat, hResult = E_POINTER, Exit);

    // This APO can only handle 1 auxiliary input
    IF_TRUE_ACTION_JUMP(m_hasAuxiliaryInput, hResult = APOERR_NUM_CONNECTIONS_INVALID, Exit);

    bSupported = FALSE;
    hResult = IsInputFormatSupportedForAec(pInputConnection->pFormat, &bSupported);
    IF_FAILED_JUMP(hResult, Exit);
    IF_TRUE_ACTION_JUMP(!bSupported, hResult = APOERR_FORMAT_NOT_SUPPORTED, Exit);

    hResult = pInputConnection->pFormat->GetUncompressedAudioFormat(&renderFormat);
    IF_FAILED_JUMP(hResult, Exit);

    IF_TRUE_ACTION_JUMP(((pbyData == nullptr) && (cbDataSize != 0)), hResult = E_INVALIDARG, Exit);
    IF_TRUE_ACTION_JUMP(((pbyData != nullptr) && (cbDataSize == 0)), hResult = E_INVALIDARG, Exit);
    if (cbDataSize == sizeof(APOInitSystemEffects3))
    {
        //
        // pbyData contains APOInitSystemEffects3 structure describing the loopback endpoint
        //
        APOInitSystemEffects3 *papoSysFxInit3 = reinterpret_cast<APOInitSystemEffects3 *>(pbyData);

        IF_TRUE_ACTION_JUMP(papoSysFxInit3->pDeviceCollection == nullptr, hResult = E_INVALIDARG, Exit);
        UINT32 numDevices;
        hResult = papoSysFxInit3->pDeviceCollection->GetCount(&numDevices);
        IF_FAILED_JUMP(hResult, Exit);
        IF_TRUE_ACTION_JUMP(numDevices <= 0, hResult = E_INVALIDARG, Exit);

        CComPtr<IMMDevice> loopbackDevice;
        hResult = papoSysFxInit3->pDeviceCollection->Item(numDevices - 1, &loopbackDevice);
        IF_FAILED_JUMP(hResult, Exit);
        m_stats.SetRender(loopbackDevice);
    }
    else
    {
        //
        // pbyData contains APOInitSystemEffects2 structure describing the render endpoint
        //
    }

    // Commit only after every check passed, so a rejected call leaves the existing input intact.
    m_auxiliaryInputId = dwInputId;
    m_hasAuxiliaryInput = true;
    m_maxRenderFrames = pInputConnection->u32MaxFrameCount;
    m_renderSamplesPerFrame = renderFormat.dwSamplesPerFrame;
    m_renderSampleRateHz = GetClosestSupportedSampleRate(renderFormat.fFramesPerSecond);
    m_renderSampleFormat = GetAecSampleFormat(renderFormat);

Exit:
    return hResult;
}

STDMETHODIMP
CAecApoMFX::RemoveAuxiliaryInput(DWORD dwInputId)
{
    HRESULT hResult = S_OK;
    ASSERT_NONREALTIME();

    IF_TRUE_ACTION_JUMP(m_bIsLocked, hResult = APOERR_APO_LOCKED, Exit);
    IF_TRUE_ACTION_JUMP(!m_bIsInitialized, hResult = APOERR_NOT_INITIALIZED, Exit);

    // This APO can only handle 1 auxiliary input
    IF_TRUE_ACTION_JUMP(!m_hasAuxiliaryInput || m_auxiliaryInputId != dwInputId, hResult = APOERR_INVALID_INPUTID, Exit);

    m_auxiliaryInputId = 0;
    m_hasAuxiliaryInput = false;
    m_maxRenderFrames = 0;
    m_renderSamplesPerFrame = 0;
    m_stats.SetRender(nullptr);
    m_renderSampleRateHz = 0;
    m_renderSampleFormat = AecSampleFormat::kUnknown;
    m_renderResampler.reset();
    m_renderResamplerLatencyQpc = 0;
    ResetRenderReferenceState();

Exit:
    return hResult;
}

STDMETHODIMP
CAecApoMFX::IsInputFormatSupported(IAudioMediaType *pRequestedInputFormat,
                                   IAudioMediaType **ppSupportedInputFormat)
{
    ASSERT_NONREALTIME();
    HRESULT hResult = S_OK;
    BOOL bSupported = FALSE;

    IF_TRUE_ACTION_JUMP((pRequestedInputFormat == nullptr) || (ppSupportedInputFormat == nullptr), hResult = E_POINTER, Exit);
    *ppSupportedInputFormat = nullptr;

    bSupported = FALSE;
    hResult = IsInputFormatSupportedForAec(pRequestedInputFormat, &bSupported);
    IF_FAILED_JUMP(hResult, Exit);

    if (!bSupported)
    {
        hResult = CreatePreferredInputMediaTypeForRequest(pRequestedInputFormat, ppSupportedInputFormat);
        IF_FAILED_JUMP(hResult, Exit);
        return S_FALSE;
    }

    pRequestedInputFormat->AddRef();
    *ppSupportedInputFormat = pRequestedInputFormat;

Exit:
    return hResult;
}

// IAPOAuxiliaryInputRT
STDMETHODIMP_(void)
CAecApoMFX::AcceptInput(DWORD dwInputId,
                        const APO_CONNECTION_PROPERTY *pInputConnection)
{
    ASSERT_REALTIME();
    ATLASSERT(m_bIsInitialized);
    ATLASSERT(m_bIsLocked);

    auto *stats = m_stats.Active();
    if (stats) ++stats->acceptCalls;
    if (m_audioSignalProcessingMode == AUDIO_SIGNALPROCESSINGMODE_RAW || !m_hasAuxiliaryInput ||
        dwInputId != m_auxiliaryInputId || pInputConnection->u32BufferFlags == BUFFER_INVALID)
    {
        return;
    }

    const APO_CONNECTION_PROPERTY_V2 *connectionV2 =
        (pInputConnection->u32Signature == APO_CONNECTION_PROPERTY_V2_SIGNATURE)
            ? reinterpret_cast<const APO_CONNECTION_PROPERTY_V2 *>(pInputConnection)
            : nullptr;

    const UINT32 frames = pInputConnection->u32ValidFrameCount;
    if (frames > m_renderScratch.size())
    {
        if (stats) ++stats->overflows;
        return;
    }
    if (!frames)
    {
        return;
    }

    const bool inputSilent = (pInputConnection->u32BufferFlags == BUFFER_SILENT ||
                              pInputConnection->pBuffer == 0);
    const UINT64 inputQpc = (connectionV2 != nullptr) ? connectionV2->u64QPCTime : 0;
    // A render pause stops AcceptInput altogether. Never join samples across
    // such a gap or carry resampler history over to the next playback burst.
    if (inputQpc && m_nextRenderQpc &&
        QpcDistance(inputQpc, m_nextRenderQpc) > m_qpcTicksPerSecond * kRenderDiscontinuityMs / 1000)
    {
        if (stats) ++stats->discontinuities;
        m_renderAssemblyCount = 0;
        m_renderReferenceValidFrom.store(m_renderReferenceWriteCounter.load(std::memory_order_relaxed),
                                         std::memory_order_release);
        if (m_renderResampler)
        {
            speex_resampler_reset_mem(m_renderResampler.get());
        }
    }
    m_nextRenderQpc = inputQpc ? inputQpc + SamplesToQpcTicks(frames, m_renderSampleRateHz) : 0;
    ExtractMonoSamples(reinterpret_cast<const void *>(pInputConnection->pBuffer),
                       m_renderSampleFormat,
                       frames,
                       m_renderSamplesPerFrame,
                       true,
                       inputSilent,
                       m_renderScratch.data());

    if (!m_renderResampler)
    {
        QueueRenderReferenceSamples(m_renderScratch.data(), frames, inputQpc);
        return;
    }

    size_t inputOffset = 0;
    while (inputOffset < frames)
    {
        spx_uint32_t inLen = static_cast<spx_uint32_t>(frames - inputOffset);
        spx_uint32_t outLen = static_cast<spx_uint32_t>(m_renderResampledScratch.size());
        // Resampled output trails its input by the filter latency. Stamp it with the time it was
        // rendered, otherwise the reference lags the echo by that latency and short echo paths
        // become non-causal for Speex.
        UINT64 chunkQpc = 0;
        if (inputQpc != 0)
        {
            chunkQpc = inputQpc + SamplesToQpcTicks(inputOffset, m_renderSampleRateHz);
            chunkQpc = (chunkQpc > m_renderResamplerLatencyQpc) ? (chunkQpc - m_renderResamplerLatencyQpc) : 1;
        }
        const int err = speex_resampler_process_float(m_renderResampler.get(),
                                                      0,
                                                      m_renderScratch.data() + inputOffset,
                                                      &inLen,
                                                      m_renderResampledScratch.data(),
                                                      &outLen);
        if (err != RESAMPLER_ERR_SUCCESS)
        {
            break;
        }

        if (outLen > 0)
        {
            QueueRenderReferenceSamples(m_renderResampledScratch.data(), outLen, chunkQpc);
        }

        if (inLen == 0)
        {
            break;
        }
        inputOffset += inLen;
    }
}

STDMETHODIMP CAecApoMFX::GetApoNotificationRegistrationInfo(_Out_writes_(*count) APO_NOTIFICATION_DESCRIPTOR **apoNotifications, _Out_ DWORD *count)
{
    if (apoNotifications == nullptr || count == nullptr)
    {
        return E_POINTER;
    }

    *apoNotifications = nullptr;
    *count = 0;
    if (!m_captureDevice) return S_OK;

    auto *descriptor = static_cast<APO_NOTIFICATION_DESCRIPTOR *>(CoTaskMemAlloc(sizeof(APO_NOTIFICATION_DESCRIPTOR)));
    if (!descriptor) return E_OUTOFMEMORY;
    *descriptor = {};
    descriptor->type = APO_NOTIFICATION_TYPE_SYSTEM_EFFECTS_PROPERTY_CHANGE;
    auto &change = descriptor->audioSystemEffectsPropertyChange;
    change.propertyStoreContext = AecSettings::kContext;
    m_captureDevice.CopyTo(&change.device);
    *apoNotifications = descriptor;
    *count = 1;
    return S_OK;
}

// HandleNotification is called whenever there is a change that matches any of the
// APO_NOTIFICATION_DESCRIPTOR elements in the array that was returned by GetApoNotificationRegistrationInfo.
// Note that the APO will have to query each property once to get its initial value because this method is
// only invoked when any of the properties have changed.
STDMETHODIMP_(void)
CAecApoMFX::HandleNotification(_In_ APO_NOTIFICATION *apoNotification)
{
    if (apoNotification->type != APO_NOTIFICATION_TYPE_SYSTEM_EFFECTS_PROPERTY_CHANGE) return;
    const auto &change = apoNotification->audioSystemEffectsPropertyChange;
    if (change.propertyStoreContext != AecSettings::kContext ||
        change.propertyStoreType != AUDIO_SYSTEMEFFECTS_PROPERTYSTORE_TYPE_USER || !change.propertyStore)
        return;

    for (const auto &setting : AecSettings::kSettings)
    {
        if (!IsEqualPropertyKey(change.propertyKey, setting.key)) continue;
        AecSettings::Values value;
        if (FAILED(AecSettings::Read(change.propertyStore, setting, m_defaults, value))) return;

        CComCritSecLock<CComAutoCriticalSection> lock(m_effectsLock);
        const auto previous = m_settings.Load();
        auto current = previous;
        current.*setting.field = value.*setting.field;
        m_settings.Store(current);
        if (m_processing && previous.diagnostics != current.diagnostics)
            m_stats.Enable(current.diagnostics != 0, m_audioSignalProcessingMode, m_sampleRateHz,
                           m_renderSampleRateHz, m_hasAuxiliaryInput);
        if ((previous.EchoPercent() != 0) != (current.EchoPercent() != 0) ||
            (previous.NoisePercent() != 0) != (current.NoisePercent() != 0))
        {
            if (m_effectsEvent) SetEvent(m_effectsEvent);
            if (m_controllableEvent) SetEvent(m_controllableEvent);
        }
        return;
    }
}
