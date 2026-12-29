#include <windows.h>
#include <atlbase.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>

#include "Activation.h"
#include "AudioSettings.h"
#include "../installer/EndpointBinding.h"
#include "../installer/StreamEffects.h"

using EndpointFx::Property;

static std::wstring DeviceName(IMMDevice *device, const std::wstring &fallback)
{
    CComPtr<IPropertyStore> properties;
    Property name;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) &&
        SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR)
        return name.pwszVal;
    return fallback;
}

HRESULT AudioSettings::Open()
{
    HRESULT hr = GetActivatedEndpointId(m_id);
    if (FAILED(hr)) return hr;

    CComPtr<IMMDevice> device;
    CComPtr<IMMDeviceEnumerator> enumerator;
    hr = enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator));
    if (FAILED(hr)) return hr;
    hr = enumerator->GetDevice(m_id.c_str(), &device);
    if (FAILED(hr)) return hr;
    CComQIPtr<IMMEndpoint> endpoint(device);
    EDataFlow flow;
    if (!endpoint || FAILED(endpoint->GetDataFlow(&flow)) || flow != eCapture) return E_INVALIDARG;

    m_name = DeviceName(device, m_id);

    hr = AecSettings::Open(device, &m_effects);
    if (FAILED(hr)) return hr;
    AecSettings::Values defaults;
    hr = AecSettings::Load(m_effects, defaults, m_values, &m_invalid);
    if (FAILED(hr) || !m_values.diagnostics) return hr;

    // Clear a diagnostic session left behind by an abnormal exit.
    auto values = m_values;
    values.diagnostics = 0;
    return Save(values);
}

HRESULT AudioSettings::Save(const AecSettings::Values &values)
{
    // Opening/closing the window or toggling diagnostics must not rewrite effects.
    // Clear damaged overrides with the next actual edit, in the same commit.
    const bool repair = m_invalid.any() && std::ranges::any_of(AecSettings::kSettings, [&](const auto &setting)
    {
        return setting.field != &AecSettings::Values::diagnostics &&
               m_values.*setting.field != values.*setting.field;
    });
    CComPtr<IPropertyStore> store;
    for (const auto &setting : AecSettings::kSettings)
    {
        const auto number = values.*setting.field;
        const bool changed = m_values.*setting.field != number;
        if (!changed && !(repair && m_invalid[setting.key.pid])) continue;
        if (!store)
        {
            HRESULT hr = m_effects->OpenUserPropertyStore(STGM_READWRITE, &store);
            if (FAILED(hr)) return hr;
        }
        Property value;
        if (changed && (setting.field != &AecSettings::Values::diagnostics || number))
            InitPropVariantFromUInt32(static_cast<ULONG>(number), &value);
        const HRESULT hr = store->SetValue(setting.key, value);
        if (FAILED(hr)) return hr;
    }
    if (!store) return S_OK;
    const HRESULT hr = store->Commit();
    if (SUCCEEDED(hr))
    {
        m_values = values;
        if (repair) m_invalid.reset();
    }
    return hr;
}

HRESULT AudioSettings::RestoreDefaults()
{
    CComPtr<IPropertyStore> user;
    HRESULT hr = m_effects->OpenUserPropertyStore(STGM_READWRITE, &user);
    if (FAILED(hr)) return hr;
    // Remove only this app's overrides. The driver supplies the effective defaults.
    Property empty;
    for (const auto &setting : AecSettings::kSettings)
    {
        hr = user->SetValue(setting.key, empty);
        if (FAILED(hr)) return hr;
    }
    hr = user->Commit();
    if (FAILED(hr)) return hr;
    user.Release();
    AecSettings::Values defaults, values;
    hr = AecSettings::Load(m_effects, defaults, values, &m_invalid);
    if (SUCCEEDED(hr)) m_values = values;
    return hr;
}

std::wstring AudioSettings::StreamStatus()
{
    std::wstring status;
    for (const auto &mode : StreamEffects::kModes)
    {
        const auto report = StreamEffects::ReadReport(m_id.c_str(), mode);
        if (report.text.empty()) continue;
        if (!status.empty()) status += L"\n\n";
        status += report.text;
        if (!report.renderId.empty())
        {
            // Resolve each playback endpoint once, outside the audio process.
            auto [entry, inserted] = m_playbackNames.try_emplace(report.renderId, report.renderId);
            if (inserted)
            {
                CComPtr<IMMDeviceEnumerator> enumerator;
                CComPtr<IMMDevice> device;
                if (SUCCEEDED(enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator))) &&
                    SUCCEEDED(enumerator->GetDevice(report.renderId.c_str(), &device)))
                    entry->second = DeviceName(device, report.renderId);
            }
            status += L"\nPlayback device: " + entry->second;
        }
    }
    if (status.empty()) status = L"No active Aec3Apo stream. Start a call or recording with this microphone.";
    return status;
}
