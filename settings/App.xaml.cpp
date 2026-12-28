#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#define DISABLE_XAML_GENERATED_MAIN
#include "App.xaml.g.hpp"
#include "XamlMetaDataProvider.g.cpp"
#include "XamlTypeInfo.Impl.g.cpp"
#include "XamlTypeInfo.g.cpp"
#include <format>

namespace winrt::Aec3ApoSettings::implementation
{
    void App::OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const &)
    {
        try
        {
            m_window = make<MainWindow>();
            m_window.Activate();
        }
        catch (const hresult_error &error)
        {
            const auto message = std::format(L"Could not open microphone settings (0x{:08X}).\n"
                L"Open More settings from the microphone's Audio enhancements in Windows Settings.",
                static_cast<uint32_t>(error.code().value));
            MessageBoxW(nullptr, message.c_str(), L"Aec3Apo Settings", MB_OK | MB_ICONERROR);
            Exit();
        }
    }
}
