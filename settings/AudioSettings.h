#pragma once

#include "../src/AecSettings.h"
#include <string>

class AudioSettings
{
public:
    HRESULT Open();
    HRESULT Save(const AecSettings::Values &values);
    HRESULT RestoreDefaults();
    std::wstring StreamStatus() const;

    const std::wstring &Name() const { return m_name; }
    const AecSettings::Values &Values() const { return m_values; }

private:
    std::wstring m_id;
    std::wstring m_name;
    CComPtr<IAudioSystemEffectsPropertyStore> m_effects;
    AecSettings::Values m_values;
};
