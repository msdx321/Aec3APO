#include <windows.h>
#include <atlbase.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>

#include "Activation.h"
#include "AudioSettings.h"
#include "../installer/EndpointBinding.h"
#include "../installer/StreamEffects.h"

#include <format>

using EndpointFx::Property;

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

    CComPtr<IPropertyStore> properties;
    Property name;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) &&
        SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR)
        m_name = name.pwszVal;
    else m_name = m_id;

    hr = AecSettings::Open(device, &m_effects);
    if (FAILED(hr)) return hr;
    AecSettings::Values defaults;
    hr = AecSettings::Load(m_effects, defaults, m_values);
    if (FAILED(hr) || !m_values.diagnostics) return hr;

    // Clear a diagnostic session left behind by an abnormal exit.
    auto values = m_values;
    values.diagnostics = 0;
    return Save(values);
}

HRESULT AudioSettings::Save(const AecSettings::Values &values)
{
    CComPtr<IPropertyStore> store;
    for (const auto &setting : AecSettings::kSettings)
    {
        const auto number = values.*setting.field;
        if (m_values.*setting.field == number) continue;
        if (!store)
        {
            HRESULT hr = m_effects->OpenUserPropertyStore(STGM_READWRITE, &store);
            if (FAILED(hr)) return hr;
        }
        Property value;
        if (setting.field != &AecSettings::Values::diagnostics || number)
            InitPropVariantFromUInt32(static_cast<ULONG>(number), &value);
        const HRESULT hr = store->SetValue(setting.key, value);
        if (FAILED(hr)) return hr;
    }
    if (!store) return S_OK;
    const HRESULT hr = store->Commit();
    if (SUCCEEDED(hr)) m_values = values;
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
    hr = AecSettings::Load(m_effects, defaults, values);
    if (SUCCEEDED(hr)) m_values = values;
    return hr;
}

std::wstring AudioSettings::StreamStatus() const
{
    std::wstring status;
    for (const auto &mode : StreamEffects::kModes)
    {
        const auto *stats = StreamEffects::MapCounters(m_id.c_str(), mode.id);
        if (!stats) continue;
        if (stats->ready.load(std::memory_order_acquire))
        {
            const auto frames = stats->captureFrames.load();
            if (frames)
            {
                const auto applied = stats->applied.load(std::memory_order_relaxed);
                const auto voice = applied.voiceEnhancer
                    ? std::format(L"{:+.1f} dB / {} dBFS", applied.gainHalfDb * 0.5, applied.thresholdDb)
                    : L"Off";
                if (!status.empty()) status += L"\n";
                status += std::format(L"{}    AEC {}%    RNNoise {}%    Voice {}    {} frames",
                                      mode.name, applied.EchoPercent(), applied.NoisePercent(), voice, frames);
            }
        }
        UnmapViewOfFile(stats);
    }
    if (status.empty()) status = L"No active Aec3Apo stream detected.";
    return status;
}
