#include "pch.h"
#include "MainWindow.xaml.h"
#include "MainWindow.g.cpp"
#include "MainWindow.xaml.g.hpp"
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <algorithm>
#include <array>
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
        // Use the same fields for applying and recognizing a preset. Timing is in 10 ms frames.
        constexpr AecSettings::Setting kPresetFields[] = {
            AecSettings::kAdaptive, AecSettings::kNoiseMix, AecSettings::kSpeechThreshold, AecSettings::kSpeechProtection,
            AecSettings::kPauseReduction, AecSettings::kHold, AecSettings::kFade
        };
        using NoiseLevels = std::array<int8_t, std::size(kPresetFields)>;
        constexpr NoiseLevels NoiseLevelsOf(const AecSettings::Values &values)
        {
            NoiseLevels levels{};
            for (size_t i = 0; i < levels.size(); ++i)
                levels[i] = values.*kPresetFields[i].field;
            return levels;
        }

        struct NoisePreset
        {
            PCWSTR name;
            NoiseLevels levels;
        };
        constexpr NoisePreset kPresets[] = {
            {L"Default", NoiseLevelsOf(AecSettings::Values{})},
            {L"Natural voice",      {1,  85, 35, 40,  6, 30, 25}},
            {L"Gaming chat",        {1, 100, 50, 25, 18, 20, 15}},
            {L"Strong suppression", {1, 100, 65, 10, 30, 15, 10}},
        };

        int SelectedPreset(const AecSettings::Values &values)
        {
            if (!values.noiseSuppression) return -1;
            const auto levels = NoiseLevelsOf(values);
            for (size_t i = 0; i < std::size(kPresets); ++i)
                if (levels == kPresets[i].levels) return static_cast<int>(i);
            return -1;
        }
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
        for (const auto &preset : kPresets)
            NoisePresetBox().Items().Append(box_value(hstring{preset.name}));
        NoisePresetBox().SelectionChanged([this](auto const &, auto const &)
        {
            if (m_updating || m_closed) return;
            const int index = NoisePresetBox().SelectedIndex();
            if (index < 0 || index == SelectedPreset(m_edits)) return;
            const auto &levels = kPresets[index].levels;
            m_edits.noiseSuppression = 1;
            for (size_t i = 0; i < levels.size(); ++i)
                m_edits.*kPresetFields[i].field = levels[i];
            SaveChanges();
            ShowValues();
        });

        auto bindSwitch = [this](ToggleSwitch const &control, AecSettings::Setting setting)
        {
            control.Toggled([this, setting](Windows::Foundation::IInspectable const &sender, auto const &)
            {
                if (m_updating || m_closed) return;
                m_edits.*setting.field = sender.as<ToggleSwitch>().IsOn();
                SaveChanges();
                UpdateNoiseControls();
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
            const bool affectsPreset = std::ranges::find(kPresetFields, setting.field, &AecSettings::Setting::field)
                                       != std::end(kPresetFields);
            slider.ValueChanged([this, update, setting, scale, affectsPreset](auto const &, auto const &args)
            {
                update(args.NewValue());
                if (m_updating || m_closed) return;
                m_edits.*setting.field = static_cast<int8_t>(std::lround(args.NewValue() / scale));
                if (affectsPreset) UpdateNoiseControls();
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
        bindSlider(Gain(), GainValue(), AecSettings::kGain, 0.5, L"{:+.1f} dB");
        bindSlider(Threshold(), ThresholdValue(), AecSettings::kThreshold, 1, L"{:.0f} dBFS");
    }

    void MainWindow::UpdateNoiseControls()
    {
        const int selected = SelectedPreset(m_edits);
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
