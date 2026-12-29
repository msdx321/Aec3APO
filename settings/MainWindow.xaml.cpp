#include "pch.h"
#include "MainWindow.xaml.h"
#include "MainWindow.g.cpp"
#include "MainWindow.xaml.g.hpp"
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <algorithm>
#include <span>
#include <chrono>
#include <cmath>
#include <format>

namespace winrt::Aec3ApoSettings::implementation
{
    using namespace Microsoft::UI::Xaml;
    using namespace Microsoft::UI::Xaml::Controls;
    using namespace std::chrono_literals;

    namespace
    {
        struct Preset
        {
            PCWSTR name;
            AecSettings::Values values;
            PCWSTR hint = nullptr;
        };

        // Apply and recognize only the fields owned by this group. In particular,
        // voice presets leave the user's output gain and noise settings alone.
        struct PresetGroup
        {
            std::span<const AecSettings::Setting> fields;
            std::span<const Preset> presets;

            int Find(const AecSettings::Values &values) const
            {
                for (size_t i = 0; i < presets.size(); ++i)
                {
                    if (std::ranges::all_of(fields, [&](const auto &s) {
                        return values.*s.field == presets[i].values.*s.field;
                    })) return static_cast<int>(i);
                }
                return -1;
            }

            void Apply(int index, AecSettings::Values &values) const
            {
                for (const auto &s : fields) values.*s.field = presets[index].values.*s.field;
            }
        };

        constexpr AecSettings::Setting kNoiseFields[] = {
            AecSettings::kNoiseSuppression, AecSettings::kAdaptive, AecSettings::kNoiseMix,
            AecSettings::kSpeechThreshold, AecSettings::kSpeechProtection,
            AecSettings::kPauseReduction, AecSettings::kHold, AecSettings::kFade
        };
        constexpr Preset kNoisePresets[] = {
            {L"Default", {}},
            {L"Natural voice", {.noiseMix = 85, .adaptive = 1, .speechThreshold = 35, .speechProtection = 40,
                                .pauseReductionDb = 6, .holdFrames = 30, .fadeFrames = 25}},
            {L"Gaming chat", {.adaptive = 1, .pauseReductionDb = 18}},
            {L"Strong suppression", {.adaptive = 1, .speechThreshold = 65, .speechProtection = 10,
                                     .pauseReductionDb = 30, .holdFrames = 15, .fadeFrames = 10}},
        };
        constexpr PresetGroup kNoise{kNoiseFields, kNoisePresets};

        constexpr AecSettings::Setting kVoiceFields[] = {
            AecSettings::kVoiceEnhancer, AecSettings::kWarmth, AecSettings::kLowMids,
            AecSettings::kPresence, AecSettings::kAir, AecSettings::kDeEssThreshold, AecSettings::kThreshold
        };
        constexpr Preset kVoicePresets[] = {
            {L"Default", {}, L"Original tone and compression."},
            {L"Intimate", {.thresholdDb = -20, .warmth = 26, .lowMids = -15, .presence = 3, .air = 10,
                           .deEssThresholdDb = -29}, L"Warm, close and soft on consonants."},
            {L"Velvet", {.thresholdDb = -21, .warmth = 35, .lowMids = -20, .presence = -5, .air = 0,
                         .deEssThresholdDb = -31}, L"Full low notes with a darker top end."},
            {L"Broadcast", {.thresholdDb = -20, .warmth = 10, .lowMids = -20, .presence = 20, .air = 15,
                            .deEssThresholdDb = -26}, L"Clearer words in a busy mix."},
        };
        constexpr PresetGroup kVoice{kVoiceFields, kVoicePresets};
    }

    MainWindow::MainWindow()
    {
        check_hresult(m_audio.Open());
        InitializeComponent();
        if (const auto icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1)))
            AppWindow().SetIcon(Microsoft::UI::GetIconIdFromIcon(icon));
        AppWindow().TitleBar().PreferredTheme(Microsoft::UI::Windowing::TitleBarTheme::UseDefaultAppMode);
        HWND hwnd{};
        check_hresult(this->try_as<IWindowNative>()->get_WindowHandle(&hwnd));
        const int dpi = GetDpiForWindow(hwnd);
        AppWindow().ResizeClient({MulDiv(684, dpi, 96), MulDiv(660, dpi, 96)});
        DeviceName().Text(m_audio.Name());

        // Limit CAPX commits during a drag, including keyboard repeats. Keep the final value.
        m_saveTimer.Interval(60ms);
        m_saveTimer.Tick([this](auto const &, auto const &) { SaveChanges(); });
        m_streamTimer.Interval(500ms);
        m_streamTimer.Tick([this](auto const &, auto const &)
        {
            if (!m_closed && m_audio.Values().diagnostics) StreamStatus().Text(m_audio.StreamStatus());
        });

        BindEffects();
        ShowValues();
        Diagnostics().Click([this](auto const &, auto const &)
        {
            m_edits.diagnostics = Diagnostics().IsChecked().Value();
            SaveChanges();
            UpdateDiagnostics();
        });
        CopyReportButton().Click([this](auto const &, auto const &)
        {
            using namespace Windows::ApplicationModel::DataTransfer;
            try
            {
                DataPackage data;
                data.SetText(DeviceName().Text() + L"\n" + StreamStatus().Text());
                Clipboard::SetContent(data);
                Clipboard::Flush();
            }
            catch (const hresult_error &error)
            {
                ReportError(L"Copying stream diagnostics", error.code());
            }
        });
        ResetButton().Click([this](auto const &, auto const &) { ConfirmReset(); });
        CloseButton().Click([this](auto const &, auto const &) { Close(); });
        Closed([this](auto const &, auto const &) { OnClosed(); });
    }

    void MainWindow::BindEffects()
    {
        auto bindPresets = [this](ComboBox const &box, PresetGroup group)
        {
            for (const auto &preset : group.presets)
                box.Items().Append(box_value(hstring{preset.name}));
            box.SelectionChanged([this, group](Windows::Foundation::IInspectable const &sender, auto const &)
            {
                if (m_updating || m_closed) return;
                const int index = sender.as<ComboBox>().SelectedIndex();
                if (index < 0 || index == group.Find(m_edits)) return;
                group.Apply(index, m_edits);
                SaveChanges();
                ShowValues();
            });
        };
        bindPresets(NoisePresetBox(), kNoise);
        bindPresets(VoicePresetBox(), kVoice);

        auto bindSwitch = [this](ToggleSwitch const &control, AecSettings::Setting setting)
        {
            control.Toggled([this, setting](Windows::Foundation::IInspectable const &sender, auto const &)
            {
                if (m_updating || m_closed) return;
                m_edits.*setting.field = sender.as<ToggleSwitch>().IsOn();
                SaveChanges();
                UpdateNoiseControls();
                UpdateVoiceControls();
            });
        };
        bindSwitch(EchoSwitch(), AecSettings::kEchoCancellation);
        bindSwitch(NoiseSwitch(), AecSettings::kNoiseSuppression);
        bindSwitch(AdaptiveSwitch(), AecSettings::kAdaptive);
        bindSwitch(VoiceSwitch(), AecSettings::kVoiceEnhancer);

        auto bindSlider = [this](Slider const &slider, TextBlock const &readout, AecSettings::Setting setting,
                                 double scale, std::wstring_view format)
        {
            slider.Minimum(setting.minimum * scale);
            slider.Maximum(setting.maximum * scale);
            slider.StepFrequency(scale);
            slider.SmallChange(scale);
            slider.LargeChange(5 * scale);
            auto update = [readout, format](double value)
            {
                readout.Text(std::vformat(format, std::make_wformat_args(value)));
            };
            slider.ValueChanged([this, update, setting, scale](auto const &, auto const &args)
            {
                update(args.NewValue());
                if (m_updating || m_closed) return;
                m_edits.*setting.field = static_cast<int8_t>(std::lround(args.NewValue() / scale));
                if (std::ranges::find(kNoise.fields, setting.field, &AecSettings::Setting::field) != kNoise.fields.end())
                    UpdateNoiseControls();
                if (std::ranges::find(kVoice.fields, setting.field, &AecSettings::Setting::field) != kVoice.fields.end())
                    UpdateVoiceControls();
                if (!m_saveTimer.IsEnabled()) m_saveTimer.Start();
            });
            update(slider.Value());
        };
        bindSlider(EchoMix(), EchoMixValue(), AecSettings::kEchoMix, 1, L"{:.0f}%");
        bindSlider(NoiseMix(), NoiseMixValue(), AecSettings::kNoiseMix, 1, L"{:.0f}%");
        bindSlider(SpeechThreshold(), SpeechThresholdValue(), AecSettings::kSpeechThreshold, 1, L"{:.0f}%");
        bindSlider(Protection(), ProtectionValue(), AecSettings::kSpeechProtection, 1, L"{:.0f}%");
        bindSlider(PauseReduction(), PauseReductionValue(), AecSettings::kPauseReduction, 1, L"{:.0f} dB");
        bindSlider(HoldTime(), HoldTimeValue(), AecSettings::kHold, 10, L"{:.0f} ms");
        bindSlider(FadeTime(), FadeTimeValue(), AecSettings::kFade, 10, L"{:.0f} ms");
        bindSlider(Warmth(), WarmthValue(), AecSettings::kWarmth, 0.1, L"{:+.1f} dB");
        bindSlider(LowMids(), LowMidsValue(), AecSettings::kLowMids, 0.1, L"{:+.1f} dB");
        bindSlider(Presence(), PresenceValue(), AecSettings::kPresence, 0.1, L"{:+.1f} dB");
        bindSlider(Air(), AirValue(), AecSettings::kAir, 0.1, L"{:+.1f} dB");
        bindSlider(DeEss(), DeEssValue(), AecSettings::kDeEssThreshold, 1, L"{:.0f} dBFS");
        bindSlider(Gain(), GainValue(), AecSettings::kGain, 0.5, L"{:+.1f} dB");
        bindSlider(Threshold(), ThresholdValue(), AecSettings::kThreshold, 1, L"{:.0f} dBFS");
    }

    void MainWindow::UpdateNoiseControls()
    {
        const int selected = kNoise.Find(m_edits);
        if (NoisePresetBox().SelectedIndex() != selected) NoisePresetBox().SelectedIndex(selected);
        const int mix = m_edits.NoisePercent();
        AdaptiveSwitch().IsEnabled(mix > 0);
        AdaptiveControls().Visibility(mix && m_edits.adaptive ? Visibility::Visible : Visibility::Collapsed);
        if (!mix)
            AdaptiveHint().Text(L"Turn on noise suppression and raise the mix to use this option.");
        else if (!m_edits.adaptive)
            AdaptiveHint().Text(L"Preserve more of your voice and lower the noise between words.");
        else
            AdaptiveHint().Text(std::format(L"RNNoise mix: {}% during speech, {}% during pauses.",
                m_edits.SpeechMix(), mix));
    }

    void MainWindow::UpdateVoiceControls()
    {
        const int selected = kVoice.Find(m_edits);
        if (VoicePresetBox().SelectedIndex() != selected) VoicePresetBox().SelectedIndex(selected);
        VoiceHint().Text(!m_edits.voiceEnhancer ? L"Choose a preset to enable Voice Enhancer." :
                         selected < 0 ? L"Custom tone and compression." : kVoice.presets[selected].hint);
    }

    void MainWindow::OnClosed()
    {
        m_closed = true;
        m_saveTimer.Stop();
        m_streamTimer.Stop();
        m_edits.diagnostics = 0;
        const HRESULT hr = m_audio.Save(m_edits);
        if (FAILED(hr))
        {
            // A failed slider write should not leave diagnostics running.
            auto last = m_audio.Values();
            last.diagnostics = 0;
            m_audio.Save(last);
            const auto message = std::format(L"Could not save final microphone settings (0x{:08X}).", ULONG(hr));
            MessageBoxW(nullptr, message.c_str(), L"Aec3Apo Settings", MB_OK | MB_ICONERROR);
        }
    }

    void MainWindow::ShowValues()
    {
        m_updating = true;
        m_edits = m_audio.Values();
        EchoSwitch().IsOn(m_edits.echoCancellation != 0);
        NoiseSwitch().IsOn(m_edits.noiseSuppression != 0);
        AdaptiveSwitch().IsOn(m_edits.adaptive != 0);
        VoiceSwitch().IsOn(m_edits.voiceEnhancer != 0);
        EchoMix().Value(m_edits.echoMix);
        NoiseMix().Value(m_edits.noiseMix);
        SpeechThreshold().Value(m_edits.speechThreshold);
        Protection().Value(m_edits.speechProtection);
        PauseReduction().Value(m_edits.pauseReductionDb);
        HoldTime().Value(m_edits.holdFrames * 10);
        FadeTime().Value(m_edits.fadeFrames * 10);
        UpdateNoiseControls();
        Warmth().Value(m_edits.warmth / 10.0);
        LowMids().Value(m_edits.lowMids / 10.0);
        Presence().Value(m_edits.presence / 10.0);
        Air().Value(m_edits.air / 10.0);
        DeEss().Value(m_edits.deEssThresholdDb);
        UpdateVoiceControls();
        Gain().Value(m_edits.gainHalfDb * 0.5);
        Threshold().Value(m_edits.thresholdDb);
        Diagnostics().IsChecked(m_edits.diagnostics != 0);
        m_updating = false;
    }

    void MainWindow::SaveChanges()
    {
        m_saveTimer.Stop();
        if (m_closed) return;
        const HRESULT hr = m_audio.Save(m_edits);
        if (FAILED(hr))
        {
            ShowValues();
            ReportError(L"Saving microphone settings", hr);
        }
        else ErrorBar().IsOpen(false);
    }

    void MainWindow::UpdateDiagnostics()
    {
        const bool enabled = m_audio.Values().diagnostics != 0;
        StreamPanel().Visibility(enabled ? Visibility::Visible : Visibility::Collapsed);
        if (enabled)
        {
            StreamStatus().Text(m_audio.StreamStatus());
            m_streamTimer.Start();
        }
        else m_streamTimer.Stop();
    }

    void MainWindow::ReportError(PCWSTR action, HRESULT hr)
    {
        ErrorBar().Message(std::format(L"{} failed (0x{:08X}).", action, ULONG(hr)));
        ErrorBar().IsOpen(true);
    }

    fire_and_forget MainWindow::ConfirmReset()
    {
        auto lifetime = get_strong();
        try
        {
            ContentDialog dialog;
            dialog.XamlRoot(Content().XamlRoot());
            dialog.Title(box_value(L"Restore defaults?"));
            dialog.Content(box_value(L"Reset all Aec3Apo effects and levels for this microphone and turn off stream diagnostics."));
            dialog.PrimaryButtonText(L"Restore defaults");
            dialog.CloseButtonText(L"Cancel");
            dialog.DefaultButton(ContentDialogButton::Close);
            if (co_await dialog.ShowAsync() != ContentDialogResult::Primary || m_closed) co_return;

            m_saveTimer.Stop();
            const HRESULT hr = m_audio.RestoreDefaults();
            if (FAILED(hr)) ReportError(L"Restoring defaults", hr);
            else ErrorBar().IsOpen(false);
            ShowValues();
            UpdateDiagnostics();
        }
        catch (const hresult_error &error)
        {
            if (!m_closed) ReportError(L"Restoring defaults", error.code());
        }
    }
}
