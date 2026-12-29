#pragma once

#include "MainWindow.g.h"
#include "AudioSettings.h"

namespace winrt::Aec3ApoSettings::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();

    private:
        void BindEffects();
        void UpdateNoiseControls();
        void UpdateVoiceControls();
        void OnClosed();
        void ShowValues();
        void SaveChanges();
        void UpdateDiagnostics();
        void ReportError(PCWSTR action, HRESULT hr);
        fire_and_forget ConfirmReset();

        AudioSettings m_audio;
        AecSettings::Values m_edits;
        Microsoft::UI::Xaml::DispatcherTimer m_saveTimer;
        Microsoft::UI::Xaml::DispatcherTimer m_streamTimer;
        bool m_updating = false;
        bool m_closed = false;
    };
}

namespace winrt::Aec3ApoSettings::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow> {};
}
