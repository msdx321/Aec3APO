#pragma once

#include <memory>

// WebRTC AEC3 for one microphone channel and one reference channel.
class Aec3
{
public:
    Aec3();
    ~Aec3();

    // Supports 8, 16, 32 and 48 kHz. Allocates, so never call it while processing.
    void Initialize(int sampleRateHz);

    // Processes one 10 ms frame in place. Pass silence when nothing is playing.
    void Process(const float *render, float *capture) noexcept;

    // Delay added to the microphone signal, in samples at the given rate.
    static int LatencySamples(int sampleRateHz) noexcept;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
