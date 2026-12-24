#include "OnsetEchoCanceller.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <emmintrin.h>

namespace
{
    // Both search windows and their halves are multiples of four.
    // Use baseline x64 SIMD for the bounded delay search.
    float Dot(const float *a, const float *b, size_t count) noexcept
    {
        __m128 sum = _mm_setzero_ps();
        for (size_t i = 0; i < count; i += 4)
        {
            sum = _mm_add_ps(sum, _mm_mul_ps(_mm_loadu_ps(a + i), _mm_loadu_ps(b + i)));
        }
        sum = _mm_add_ps(sum, _mm_movehl_ps(sum, sum));
        return _mm_cvtss_f32(_mm_add_ss(sum, _mm_shuffle_ps(sum, sum, 1)));
    }

    void Append(float *history, size_t size, const float *data, size_t count) noexcept
    {
        std::memmove(history, history + count, (size - count) * sizeof(float));
        std::copy_n(data, count, history + size - count);
    }

    struct Match
    {
        size_t offset = 0;
        float correlation = 0;
        float gain = 0;
    };

    // Search only complete, causal windows. Use absolute normalized correlation
    // so polarity, playback volume and microphone gain do not determine the lag.
    Match FindMatch(const float *signal, size_t count, const float *history,
                    size_t first, size_t last, size_t step) noexcept
    {
        Match best;
        const float power = Dot(signal, signal, count);
        if (power < 1e-8f) return best;
        for (size_t i = first; i <= last; i += step)
        {
            const float *ref = history + i;
            const float energy = Dot(ref, ref, count);
            if (energy < 1e-8f) continue;
            const float cross = Dot(signal, ref, count);
            const float score = cross * cross / (energy * power);
            if (score > best.correlation)
            {
                best = {i, score, cross / energy};
            }
        }
        best.correlation = std::sqrt(best.correlation);
        return best;
    }
}

void OnsetEchoCanceller::Process(const float *render, const float *microphone, float *residual) noexcept
{
    constexpr size_t count = kFrameSize;
    // Average before decimation. Taking the difference two samples apart
    // de-emphasizes both low rumble and noise near the 4 kHz Nyquist limit.
    auto update = [](auto &history, const float *samples, std::array<float, 2> &previous) {
        float block[kBlock];
        for (size_t i = 0; i < kBlock; ++i)
        {
            float mean = 0;
            for (size_t j = 0; j < kStride; ++j) mean += *samples++;
            mean /= static_cast<float>(kStride);
            block[i] = mean - 0.95f * previous[i % 2];
            previous[i % 2] = mean;
        }
        Append(history.data(), history.size(), block, kBlock);
    };
    update(m_mic, microphone, m_previousMic);

    // Track the filtered mic's lower envelope, falling immediately and rising
    // by ~2 dB/s. Require 6 dB above the floor, capped at -42 dBFS so ongoing
    // speech cannot keep raising its own detection threshold.
    const float *current = m_mic.data() + kWindow - kBlock;
    const float micPower = Dot(current, current, kBlock) / kBlock;
    if (micPower > 0)
        m_noisePower = std::clamp((std::min)(micPower, m_noisePower * 1.005f), kSpeechPower / 4, kSpeechPower);
    const bool micActive = micPower > 4 * m_noisePower;
    if (m_protectFrames > 0) --m_protectFrames;
    if (!render)
    {
        // The entire filter tail has drained. Still remember speech that
        // starts before the next playback stream opens.
        if (micActive) m_protectFrames = 30;
        m_activeFrames = 0;
        m_renderPower = 0;
        return;
    }
    Append(m_render.data(), m_render.size(), render, count);
    update(m_reference, render, m_previousRender);

    // Allow one second for a cold start. A sudden 12 dB rise reopens only a
    // short window, including time for the sound to reach the microphone.
    const float power = Dot(render, render, count) / static_cast<float>(count);
    if (power > 1e-6f && (!m_started || power > 16.0f * m_renderPower))
    {
        m_activeFrames = m_started ? (std::max)(m_activeFrames, 25) : 100;
        m_started = true;
    }
    m_renderPower += 0.25f * (power - m_renderPower);
    if (m_renderPower < 1e-12f) m_renderPower = 0;
    if (m_activeFrames == 0)
    {
        if (micActive && m_renderPower < 1e-6f) m_protectFrames = 30;
        return;
    }
    --m_activeFrames;

    const Match path = FindMatch(m_mic.data(), kWindow, m_reference.data(), 0, kHistory * kBlock, 1);
    // Unrelated microphone activity above the floor is evidence of near speech.
    // Cover short gaps between syllables, even if an echo becomes dominant.
    if (path.correlation < 0.4f && micActive)
        m_protectFrames = 30;
    constexpr float minPathCorrelation = 0.45f;
    if (m_protectFrames || path.correlation < minPathCorrelation) return;

    // Inside the first 10 ms partition Speex already converges quickly.
    // Avoid fitting a simultaneous near voice to the current render frame.
    if (path.offset > (kHistory - 1) * kBlock) return;

    const float micEnergy = Dot(microphone, microphone, count);
    const float remaining = Dot(residual, residual, count);
    if (remaining < 0.1f * micEnergy || remaining > 1.12f * micEnergy) return;

    // Fit at most three delayed copies around the direct path (+/- 2.5 ms).
    // Subtract only their projection, never apply a gain to the entire mic.
    const size_t first = path.offset > kBlock / 4 ? path.offset - kBlock / 4 : 0;
    const size_t last = (std::min)(path.offset + kBlock / 4, kHistory * kBlock);
    float strength = (std::min)(1.0f, (path.correlation - minPathCorrelation) / 0.10f);
    float *candidate = m_candidate.data();
    std::copy_n(residual, count, candidate);
    for (int tap = 0; tap < 3; ++tap)
    {
        const Match match = FindMatch(candidate, count, m_render.data(), first * kStride, last * kStride, 2);
        // A very quiet reference can correlate by chance with a louder voice.
        if (match.correlation < 0.32f || std::abs(match.gain) > 2.0f) break;
        if (tap == 0)
        {
            if (match.correlation < 0.39f) return;
            strength *= (std::min)(1.0f, (match.correlation - 0.39f) / 0.18f);
        }

        // A transient near voice can fit by chance on one half of the frame.
        // Require independent agreement on polarity and approximate path gain.
        const float *ref = m_render.data() + match.offset;
        const size_t half = count / 2;
        const float left = Dot(ref, ref, half);
        const float right = Dot(ref + half, ref + half, half);
        // A click can fall entirely in one half. Only compare gains if both
        // halves have enough render energy to estimate them.
        if ((std::min)(left, right) > 0.04f * (left + right))
        {
            const float a = Dot(candidate, ref, half) / left;
            const float b = Dot(candidate + half, ref + half, half) / right;
            if (a * b <= 0 || std::abs(a) > 5 * std::abs(b) || std::abs(b) > 5 * std::abs(a))
                break;
        }
        for (size_t i = 0; i < count; ++i) candidate[i] -= match.gain * ref[i];
    }

    // Taper the correction over 1 ms at both edges to avoid frame-boundary clicks.
    const size_t fade = count / 10;
    for (size_t i = 0; i < count; ++i)
    {
        const float weight = static_cast<float>((std::min)({i, count - 1 - i, fade})) / static_cast<float>(fade);
        residual[i] += strength * weight * (candidate[i] - residual[i]);
    }
}
