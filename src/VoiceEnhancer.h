//
// VoiceEnhancer.h
//
// Low-latency voice tone and dynamics processing.
//

#pragma once

#include <cstddef>

class VoiceEnhancer
{
public:
    struct Tone
    {
        int warmth, lowMids, presence, air; // tenths of a dB
        bool operator==(const Tone &) const = default;
    };

    void Initialize(int sampleRateHz, bool enabled) noexcept;
    void Process(float *samples, size_t sampleCount, bool enabled, int gainHalfDb, int thresholdDb,
                 Tone tone, int deEssThresholdDb) noexcept;

private:
    struct Biquad
    {
        void ConfigureHighPass(float sampleRateHz, float frequencyHz, float q) noexcept;
        void ConfigurePeaking(float sampleRateHz, float frequencyHz, float q, float gainDb) noexcept;
        float Process(float sample) noexcept;
        void Reset() noexcept;
        void FlushDenormals() noexcept;

        float m_b0 = 1.0f;
        float m_b1 = 0.0f;
        float m_b2 = 0.0f;
        float m_a1 = 0.0f;
        float m_a2 = 0.0f;
        float m_z1 = 0.0f;
        float m_z2 = 0.0f;
    };

    struct Equalizer
    {
        void Configure(float sampleRate, Tone tone) noexcept;
        float Process(float sample) noexcept;
        void FlushDenormals() noexcept;

        Biquad body, lowMids, presence, air;
        Tone gains{};
    };

    void ResetState() noexcept;
    float ProcessDeEsser(float sample, float threshold) noexcept;

    Biquad m_highPass;
    Equalizer m_eq;
    float m_sampleRate = 0.0f;
    float m_deEssThreshold = 0.0f;
    int m_deEssThresholdDb = 0;
    float m_deEsserLowPassState = 0.0f;
    float m_deEsserEnvelope = 0.0f;
    float m_deEsserLowPassCoefficient = 0.0f;
    float m_deEsserHighBandScale = 0.0f;
    float m_deEsserAttackCoefficient = 0.0f;
    float m_deEsserReleaseCoefficient = 0.0f;
    float m_compressorEnvelope = 0.0f;
    float m_compressorAttackCoefficient = 0.0f;
    float m_compressorReleaseCoefficient = 0.0f;
    float m_makeupGain = 1.0f;
    float m_threshold = 0.0f;
    int m_gainHalfDb = 0;
    int m_thresholdDb = 0;
    bool m_enabled = false;
};
