#pragma once

#include <array>
#include <cstddef>

// Supplement Speex while it learns a new path or a burst excites new frequencies.
// The correction is local to one 10 ms frame and never feeds back into Speex.
class OnsetEchoCanceller
{
public:
    static constexpr size_t kFrameSize = 480; // 10 ms at 48 kHz

    // When render is null after draining the tail, only track near speech.
    void Process(const float *render, const float *microphone, float *residual) noexcept;

private:
    static constexpr size_t kBlock = 80; // 10 ms at the 8 kHz search rate
    static constexpr size_t kStride = kFrameSize / kBlock;
    static constexpr size_t kHistory = 12; // 120 ms of possible acoustic delay
    static constexpr size_t kWindow = 2 * kBlock;
    static constexpr float kSpeechPower = 1.6e-5f; // -48 dBFS

    std::array<float, (kHistory + 1) * kFrameSize> m_render{};
    std::array<float, kFrameSize> m_candidate{};
    std::array<float, kHistory * kBlock + kWindow> m_reference{};
    std::array<float, kWindow> m_mic{};
    std::array<float, 2> m_previousRender{};
    std::array<float, 2> m_previousMic{};
    float m_noisePower = kSpeechPower;
    float m_renderPower = 0;
    int m_activeFrames = 0;
    int m_protectFrames = 0;
    bool m_started = false;
};
