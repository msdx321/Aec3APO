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
    constexpr float kBodyGainDb = 1.8f;
    constexpr float kPresenceFrequencyHz = 2400.0f;
    constexpr float kPresenceQ = 0.9f;
    constexpr float kPresenceGainDb = 0.8f;
    constexpr float kCompressorThreshold = 0.12589254f; // -18 dBFS
    constexpr float kCompressorAttackMs = 8.0f;
    constexpr float kCompressorReleaseMs = 120.0f;
    constexpr float kMakeupGainDb = 1.5f;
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

void VoiceEnhancer::Initialize(int sampleRateHz, bool enabled) noexcept
{
    m_enabled = false;
    m_compressorEnvelope = 0.0f;
    m_highPass.Reset();
    m_bodyEqualizer.Reset();
    m_presenceEqualizer.Reset();

    if (!enabled || sampleRateHz <= 0)
    {
        return;
    }

    const float sampleRate = static_cast<float>(sampleRateHz);
    m_highPass.ConfigureHighPass(sampleRate, kHighPassFrequencyHz, kHighPassQ);
    m_bodyEqualizer.ConfigurePeaking(sampleRate, kBodyFrequencyHz, kBodyQ, kBodyGainDb);
    m_presenceEqualizer.ConfigurePeaking(sampleRate, kPresenceFrequencyHz, kPresenceQ, kPresenceGainDb);
    m_compressorAttackCoefficient = TimeConstantCoefficient(kCompressorAttackMs, sampleRate);
    m_compressorReleaseCoefficient = TimeConstantCoefficient(kCompressorReleaseMs, sampleRate);
    m_makeupGain = DecibelsToLinear(kMakeupGainDb);
    m_enabled = true;
}

void VoiceEnhancer::Process(float *samples, size_t sampleCount) noexcept
{
    if (!m_enabled || samples == nullptr || sampleCount == 0)
    {
        return;
    }

    for (size_t i = 0; i < sampleCount; ++i)
    {
        float sample = std::isfinite(samples[i])
                           ? (std::clamp)(samples[i], -kMaximumInputMagnitude, kMaximumInputMagnitude)
                           : 0.0f;
        FlushSmallState(sample);
        sample = m_highPass.Process(sample);
        sample = m_bodyEqualizer.Process(sample);
        sample = m_presenceEqualizer.Process(sample);

        const float detector = std::fabs(sample);
        const float envelopeCoefficient = detector > m_compressorEnvelope
                                              ? m_compressorAttackCoefficient
                                              : m_compressorReleaseCoefficient;
        m_compressorEnvelope =
            (envelopeCoefficient * m_compressorEnvelope) + ((1.0f - envelopeCoefficient) * detector);

        // The square root gives a 2:1 slope above the threshold.
        const float compressorGain = m_compressorEnvelope > kCompressorThreshold
                                         ? std::sqrt(kCompressorThreshold / m_compressorEnvelope)
                                         : 1.0f;
        samples[i] = SoftLimit(sample * compressorGain * m_makeupGain);
        FlushSmallState(samples[i]);
    }

    m_highPass.FlushDenormals();
    m_bodyEqualizer.FlushDenormals();
    m_presenceEqualizer.FlushDenormals();
    FlushSmallState(m_compressorEnvelope);
}
