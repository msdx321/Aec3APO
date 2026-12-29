//
// VoiceEnhancer.cpp
//
// Low-latency voice tone and dynamics processing.
//

#include "VoiceEnhancer.h"

#include <algorithm>
#include <cmath>

namespace
{
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kHighPassFrequencyHz = 70.0f;
    constexpr float kHighPassQ = 0.70710678f;
    constexpr float kBodyFrequencyHz = 170.0f;
    constexpr float kBodyQ = 0.75f;
    constexpr float kLowMidFrequencyHz = 350.0f;
    constexpr float kPresenceFrequencyHz = 2400.0f;
    constexpr float kPresenceQ = 0.9f;
    constexpr float kAirFrequencyHz = 9000.0f;
    constexpr float kDeEsserFrequencyHz = 4500.0f;
    constexpr float kDeEsserMaximumSampleRateFraction = 0.35f;
    constexpr int kDeEsserMinimumSampleRateHz = 16000;
    constexpr float kDeEsserAttackMs = 1.5f;
    constexpr float kDeEsserReleaseMs = 70.0f;
    constexpr float kDeEsserMinimumGain = 0.70794576f; // -3 dB
    constexpr float kCompressorAttackMs = 8.0f;
    constexpr float kCompressorReleaseMs = 120.0f;
    constexpr float kLimiterKnee = 0.85f;
    constexpr float kLimiterCeiling = 0.98f;
    constexpr float kMaximumInputMagnitude = 4.0f;
    constexpr float kStateFloor = 1.0e-20f;

    float DecibelsToLinear(float decibels) noexcept
    {
        return std::pow(10.0f, decibels / 20.0f);
    }

    float TimeConstantCoefficient(float milliseconds, float sampleRateHz) noexcept
    {
        return std::exp(-1000.0f / (milliseconds * sampleRateHz));
    }

    float OnePoleLowPassCoefficient(float frequencyHz, float sampleRateHz) noexcept
    {
        return std::exp((-2.0f * kPi * frequencyHz) / sampleRateHz);
    }

    void FlushSmallState(float &state) noexcept
    {
        if (std::fabs(state) < kStateFloor)
        {
            state = 0.0f;
        }
    }

    float SoftLimit(float sample) noexcept
    {
        const float magnitude = std::fabs(sample);
        if (magnitude <= kLimiterKnee)
        {
            return sample;
        }

        const float limiterRange = kLimiterCeiling - kLimiterKnee;
        const float limitedMagnitude =
            kLimiterKnee + limiterRange * std::tanh((magnitude - kLimiterKnee) / limiterRange);
        return std::copysign(limitedMagnitude, sample);
    }
}

void VoiceEnhancer::Biquad::ConfigureHighPass(float sampleRateHz, float frequencyHz, float q) noexcept
{
    const float omega = 2.0f * kPi * frequencyHz / sampleRateHz;
    const float cosine = std::cos(omega);
    const float alpha = std::sin(omega) / (2.0f * q);
    const float inverseA0 = 1.0f / (1.0f + alpha);

    m_b0 = ((1.0f + cosine) / 2.0f) * inverseA0;
    m_b1 = -(1.0f + cosine) * inverseA0;
    m_b2 = m_b0;
    m_a1 = (-2.0f * cosine) * inverseA0;
    m_a2 = (1.0f - alpha) * inverseA0;
    Reset();
}

void VoiceEnhancer::Biquad::ConfigurePeaking(
    float sampleRateHz,
    float frequencyHz,
    float q,
    float gainDb) noexcept
{
    const float amplitude = std::pow(10.0f, gainDb / 40.0f);
    const float omega = 2.0f * kPi * frequencyHz / sampleRateHz;
    const float cosine = std::cos(omega);
    const float alpha = std::sin(omega) / (2.0f * q);
    const float a0 = 1.0f + (alpha / amplitude);
    const float inverseA0 = 1.0f / a0;

    m_b0 = (1.0f + (alpha * amplitude)) * inverseA0;
    m_b1 = (-2.0f * cosine) * inverseA0;
    m_b2 = (1.0f - (alpha * amplitude)) * inverseA0;
    m_a1 = m_b1;
    m_a2 = (1.0f - (alpha / amplitude)) * inverseA0;
    Reset();
}

float VoiceEnhancer::Biquad::Process(float sample) noexcept
{
    const float output = (m_b0 * sample) + m_z1;
    m_z1 = (m_b1 * sample) - (m_a1 * output) + m_z2;
    m_z2 = (m_b2 * sample) - (m_a2 * output);
    return output;
}

void VoiceEnhancer::Biquad::Reset() noexcept
{
    m_z1 = 0.0f;
    m_z2 = 0.0f;
}

void VoiceEnhancer::Biquad::FlushDenormals() noexcept
{
    FlushSmallState(m_z1);
    FlushSmallState(m_z2);
}

void VoiceEnhancer::Equalizer::Configure(float sampleRate, Tone tone) noexcept
{
    gains = tone;
    body.ConfigurePeaking(sampleRate, kBodyFrequencyHz, kBodyQ, tone.warmth / 10.0f);
    presence.ConfigurePeaking(sampleRate, kPresenceFrequencyHz, kPresenceQ, tone.presence / 10.0f);
    if (tone.lowMids) lowMids.ConfigurePeaking(sampleRate, kLowMidFrequencyHz, 1.0f, tone.lowMids / 10.0f);
    if (tone.air) air.ConfigurePeaking(sampleRate, kAirFrequencyHz, 0.8f, tone.air / 10.0f);
}

float VoiceEnhancer::Equalizer::Process(float sample) noexcept
{
    sample = body.Process(sample);
    if (gains.lowMids) sample = lowMids.Process(sample);
    sample = presence.Process(sample);
    if (gains.air) sample = air.Process(sample);
    return sample;
}

void VoiceEnhancer::Equalizer::FlushDenormals() noexcept
{
    body.FlushDenormals();
    lowMids.FlushDenormals();
    presence.FlushDenormals();
    air.FlushDenormals();
}

float VoiceEnhancer::ProcessDeEsser(float sample, float threshold) noexcept
{
    if (m_deEsserHighBandScale == 0.0f)
    {
        return sample;
    }

    m_deEsserLowPassState =
        ((1.0f - m_deEsserLowPassCoefficient) * sample) +
        (m_deEsserLowPassCoefficient * m_deEsserLowPassState);
    const float highBand =
        (sample - m_deEsserLowPassState) * m_deEsserHighBandScale;
    const float detector = std::fabs(highBand);
    const float envelopeCoefficient = detector > m_deEsserEnvelope
                                          ? m_deEsserAttackCoefficient
                                          : m_deEsserReleaseCoefficient;
    m_deEsserEnvelope =
        (envelopeCoefficient * m_deEsserEnvelope) + ((1.0f - envelopeCoefficient) * detector);

    const float deEsserGain = m_deEsserEnvelope > threshold
                                  ? (std::max)(
                                        kDeEsserMinimumGain,
                                        std::sqrt(threshold / m_deEsserEnvelope))
                                  : 1.0f;
    return sample + (highBand * (deEsserGain - 1.0f));
}

void VoiceEnhancer::ResetState() noexcept
{
    m_deEsserLowPassState = 0.0f;
    m_deEsserEnvelope = 0.0f;
    m_compressorEnvelope = 0.0f;
    m_highPass.Reset();
    m_eq = {};
}

void VoiceEnhancer::Initialize(int sampleRateHz, bool enabled) noexcept
{
    ResetState();
    m_enabled = enabled;
    m_deEsserHighBandScale = 0.0f;

    const float sampleRate = static_cast<float>(sampleRateHz);
    m_sampleRate = sampleRate;
    m_deEssThresholdDb = 0;
    m_highPass.ConfigureHighPass(sampleRate, kHighPassFrequencyHz, kHighPassQ);
    const float deEsserFrequency =
        (std::min)(kDeEsserFrequencyHz, sampleRate * kDeEsserMaximumSampleRateFraction);
    m_deEsserLowPassCoefficient = OnePoleLowPassCoefficient(deEsserFrequency, sampleRate);
    if (sampleRateHz >= kDeEsserMinimumSampleRateHz)
    {
        m_deEsserHighBandScale =
            (1.0f + m_deEsserLowPassCoefficient) / (2.0f * m_deEsserLowPassCoefficient);
    }
    m_deEsserAttackCoefficient = TimeConstantCoefficient(kDeEsserAttackMs, sampleRate);
    m_deEsserReleaseCoefficient = TimeConstantCoefficient(kDeEsserReleaseMs, sampleRate);
    m_compressorAttackCoefficient = TimeConstantCoefficient(kCompressorAttackMs, sampleRate);
    m_compressorReleaseCoefficient = TimeConstantCoefficient(kCompressorReleaseMs, sampleRate);
    m_threshold = 0.0f;
}

void VoiceEnhancer::Process(float *samples, size_t sampleCount, bool enabled, int gainHalfDb, int thresholdDb,
                            Tone tone, int deEssThresholdDb) noexcept
{
    if ((!enabled && !m_enabled) || samples == nullptr || sampleCount == 0)
    {
        return;
    }

    // Omit the air band on narrow-band streams instead of moving it into the speech range.
    if (m_sampleRate <= 2.0f * kAirFrequencyHz) tone.air = 0;
    // Crossfade two stable filters for one frame only when the tone changes.
    const bool eqChanged = tone != m_eq.gains;
    const bool crossfade = eqChanged && m_threshold != 0.0f && m_enabled && enabled;
    Equalizer next;
    if (eqChanged) (crossfade ? next : m_eq).Configure(m_sampleRate, tone);
    // Round only once to preserve the original -24 dBFS threshold exactly.
    const bool adjustDeEss = deEssThresholdDb != m_deEssThresholdDb;
    const float deEssThreshold = adjustDeEss
        ? static_cast<float>(std::pow(10.0, deEssThresholdDb / 20.0)) : m_deEssThreshold;

    // Ramp gain and thresholds over the same frame as the bypass crossfade.
    const bool adjust = gainHalfDb != m_gainHalfDb || thresholdDb != m_thresholdDb || m_threshold == 0.0f;
    const float gain = adjust ? DecibelsToLinear(gainHalfDb * 0.5f) : m_makeupGain;
    const float threshold = adjust ? DecibelsToLinear(static_cast<float>(thresholdDb)) : m_threshold;
    if (m_threshold == 0.0f)
    {
        m_makeupGain = gain;
        m_threshold = threshold;
        m_deEssThreshold = deEssThreshold;
    }
    const bool switching = enabled != m_enabled;
    const float step = 1.0f / static_cast<float>(sampleCount);
    for (size_t i = 0; i < sampleCount; ++i)
    {
        float sample = std::isfinite(samples[i])
                           ? (std::clamp)(samples[i], -kMaximumInputMagnitude, kMaximumInputMagnitude)
                           : 0.0f;
        FlushSmallState(sample);
        const float dry = sample;
        const float progress = static_cast<float>(i + 1) * step;
        sample = m_highPass.Process(sample);
        const float filtered = m_eq.Process(sample);
        sample = crossfade ? std::lerp(filtered, next.Process(sample), progress) : filtered;
        sample = ProcessDeEsser(sample, adjustDeEss ? std::lerp(m_deEssThreshold, deEssThreshold, progress)
                                                   : deEssThreshold);

        const float detector = std::fabs(sample);
        const float envelopeCoefficient = detector > m_compressorEnvelope
                                              ? m_compressorAttackCoefficient
                                              : m_compressorReleaseCoefficient;
        m_compressorEnvelope =
            (envelopeCoefficient * m_compressorEnvelope) + ((1.0f - envelopeCoefficient) * detector);

        // The square root gives a 2:1 slope above the threshold.
        const float limit = adjust ? std::lerp(m_threshold, threshold, progress) : threshold;
        const float makeup = adjust ? std::lerp(m_makeupGain, gain, progress) : gain;
        const float compressorGain = m_compressorEnvelope > limit
                                         ? std::sqrt(limit / m_compressorEnvelope)
                                         : 1.0f;
        samples[i] = SoftLimit(sample * compressorGain * makeup);
        if (switching)
        {
            samples[i] = std::lerp(dry, samples[i], enabled ? progress : 1.0f - progress);
        }
        FlushSmallState(samples[i]);
    }

    if (crossfade) m_eq = next;
    m_deEssThreshold = deEssThreshold;
    m_deEssThresholdDb = deEssThresholdDb;
    m_gainHalfDb = gainHalfDb;
    m_thresholdDb = thresholdDb;
    m_makeupGain = gain;
    m_threshold = threshold;
    m_enabled = enabled;
    if (!enabled)
    {
        ResetState();
        return;
    }

    m_highPass.FlushDenormals();
    m_eq.FlushDenormals();
    FlushSmallState(m_deEsserLowPassState);
    FlushSmallState(m_deEsserEnvelope);
    FlushSmallState(m_compressorEnvelope);
}
