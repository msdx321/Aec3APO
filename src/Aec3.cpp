#include "Aec3.h"

#include <algorithm>
#include <optional>

#include "api/audio/audio_processing.h"
#include "modules/audio_processing/aec3/echo_canceller3.h"
#include "modules/audio_processing/audio_buffer.h"
#include "modules/audio_processing/high_pass_filter.h"
#include "system_wrappers/include/denormal_disabler.h"

namespace
{
    constexpr int kBandRateHz = 16000; // AEC3 splits higher rates into 16 kHz bands.

    // AEC3 cannot cancel echo that arrives within about 1 ms of the reference, as it can when
    // the speaker sits next to the microphone. Holding the microphone back 2 ms avoids that.
    constexpr int kCaptureDelaySamples = 32; // At kBandRateHz.

    // WebRTC's defaults suppress echo well but also cut the near-end voice during double talk.
    // These values were tuned on real speaker echo to keep the voice while still removing the
    // echo within the first second of playback.
    webrtc::EchoCanceller3Config MakeConfig()
    {
        webrtc::EchoCanceller3Config config;

        // The delay estimator cannot detect delays under about 3 ms, and starting from WebRTC's
        // default of 20 ms would leave such echo uncancelled.
        config.delay.default_delay = 0;
        config.delay.fixed_capture_delay_samples = kCaptureDelaySamples;

        // Switching between the two filter outputs distorts the voice.
        config.filter.enable_coarse_filter_output_usage = false;
        config.filter.refined.error_floor = 0.00025f;
        config.filter.initial_state_seconds = 1.0f;

        // Assume a weak echo path until the filter converges. Headphones produce no echo, and
        // the default of 1 treats everything played as echo.
        config.ep_strength.default_gain = 0.05f;
        config.ep_strength.nearend_len = 0.3f;

        // Switch to the gentle tuning as soon as someone speaks, except while still converging.
        auto &suppressor = config.suppressor;
        suppressor.dominant_nearend_detection.enr_threshold = 4.0f;
        suppressor.dominant_nearend_detection.trigger_threshold = 1;
        suppressor.dominant_nearend_detection.use_during_initial_phase = false;
        suppressor.normal_tuning.mask_lf.enr_transparent = 0.2f;
        suppressor.normal_tuning.mask_lf.enr_suppress = 0.25f;
        suppressor.nearend_tuning.mask_lf.enr_transparent = 2.5f;
        suppressor.nearend_tuning.mask_lf.enr_suppress = 3.5f;
        suppressor.nearend_tuning.mask_hf.enr_transparent = 6.0f;
        suppressor.nearend_tuning.mask_hf.enr_suppress = 9.0f;
        suppressor.nearend_tuning.max_inc_factor = 50.0f;
        return config;
    }
}

struct Aec3::State
{
    explicit State(int rate)
        : processRate((std::max)(rate, kBandRateHz)),
          stream(rate, 1),
          render(rate, 1, processRate, 1, rate, 1),
          capture(rate, 1, processRate, 1, rate, 1),
          highPass(kBandRateHz, 1),
          canceller(MakeConfig(), std::nullopt, processRate, 1, 1)
    {
    }

    const int processRate;
    const webrtc::StreamConfig stream;
    webrtc::AudioBuffer render;
    webrtc::AudioBuffer capture;
    webrtc::HighPassFilter highPass;
    webrtc::EchoCanceller3 canceller;
};

Aec3::Aec3() = default;
Aec3::~Aec3() = default;

void Aec3::Initialize(int sampleRateHz)
{
    m_state = std::make_unique<State>(sampleRateHz);
}

void Aec3::Process(const float *render, float *capture) noexcept
{
    webrtc::DenormalDisabler denormals;
    State &s = *m_state;
    const bool split = s.processRate > kBandRateHz;

    s.render.CopyFrom(&render, s.stream);
    if (split) s.render.SplitIntoFrequencyBands();
    s.canceller.AnalyzeRender(&s.render);

    s.capture.CopyFrom(&capture, s.stream);
    s.canceller.AnalyzeCapture(&s.capture);
    if (split) s.capture.SplitIntoFrequencyBands();
    // AEC3 expects the lowest band without DC and rumble.
    s.highPass.Process(&s.capture, true);
    s.canceller.ProcessCapture(&s.capture, false);
    if (split) s.capture.MergeFrequencyBands();
    s.capture.CopyTo(s.stream, &capture);
}

int Aec3::LatencySamples(int sampleRateHz) noexcept
{
    // Measured. The canceller itself takes 8 ms plus kCaptureDelaySamples, and the rest comes
    // from splitting into bands or, at 8 kHz, resampling to 16 kHz.
    switch (sampleRateHz)
    {
    case 8000: return 104;
    case 32000: return 323;
    case 48000: return 526;
    default: return sampleRateHz / 100;
    }
}
