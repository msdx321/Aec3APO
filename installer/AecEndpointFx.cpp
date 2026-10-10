//
// AecEndpointFx.cpp
//
// Attaches the Aec3Apo MFX to a capture endpoint, or detaches it, by writing the
// endpoint's FX property store. The FX store is owned by the audio endpoint
// builder, so it is written through the policy config interface the Sound control
// panel uses rather than the registry.
//
// Usage:
//   AecEndpointFx list
//   AecEndpointFx set   <endpoint-id|default> <apo-clsid>
//   AecEndpointFx clear <endpoint-id|default|all> <apo-clsid>
//
// "default" selects the default communications capture endpoint; "all" clears the
// APO from every active capture endpoint that uses it.
//

#include <windows.h>
#include <atlbase.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>

#include <cstdio>
#include <string>

namespace
{
    // Undocumented, stable since Windows 7: IPolicyConfig as implemented by CPolicyConfigClient.
    struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
        virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY &, PROPVARIANT *) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY &, PROPVARIANT *) = 0;
    };

    constexpr CLSID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

    // From audioenginebaseapo.h; defined locally so the tool needs no WDK headers.
    constexpr PROPERTYKEY kFxModeEffectClsid = {{0xD04E05A6, 0x594B, 0x4fb6, {0xA8, 0x0D, 0x01, 0xAF, 0x5E, 0xED, 0x7D, 0x1D}}, 6};
    constexpr PROPERTYKEY kMfxProcessingModesForStreaming = {{0xD3993A3F, 0x99C2, 0x4402, {0xB5, 0xEC, 0xA9, 0x2A, 0x03, 0x67, 0x66, 0x4B}}, 6};

    PCWSTR kStreamingModes[] = {
        L"{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}", // AUDIO_SIGNALPROCESSINGMODE_DEFAULT
        L"{98951333-B9CD-48B1-A0A3-FF40682D73F7}", // AUDIO_SIGNALPROCESSINGMODE_COMMUNICATIONS
        L"{FC1CFC9B-B9D6-4CFA-B5E0-4BB2166878B2}", // AUDIO_SIGNALPROCESSINGMODE_SPEECH
        L"{9E90EA20-B493-4FD1-A1A8-7E1361A956CF}", // AUDIO_SIGNALPROCESSINGMODE_RAW
    };

    std::wstring FriendlyName(IMMDevice *device)
    {
        CComPtr<IPropertyStore> store;
        PROPVARIANT value;
        PropVariantInit(&value);
        std::wstring name = L"(unknown)";
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) &&
            SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
        {
            name = value.pwszVal;
        }
        PropVariantClear(&value);
        return name;
    }

    std::wstring ReadModeEffect(IPolicyConfig *policy, PCWSTR endpointId)
    {
        PROPVARIANT value;
        PropVariantInit(&value);
        std::wstring clsid;
        if (SUCCEEDED(policy->GetPropertyValue(endpointId, TRUE, kFxModeEffectClsid, &value)) && value.vt == VT_LPWSTR)
        {
            clsid = value.pwszVal;
        }
        PropVariantClear(&value);
        return clsid;
    }

    HRESULT ResolveEndpointId(IMMDeviceEnumerator *enumerator, PCWSTR requested, std::wstring &endpointId)
    {
        CComPtr<IMMDevice> device;
        HRESULT hr = (_wcsicmp(requested, L"default") == 0)
                         ? enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device)
                         : enumerator->GetDevice(requested, &device);
        if (FAILED(hr))
        {
            return hr;
        }

        LPWSTR id = nullptr;
        hr = device->GetId(&id);
        if (SUCCEEDED(hr))
        {
            endpointId = id;
            CoTaskMemFree(id);
            wprintf(L"Endpoint: %s (%s)\n", FriendlyName(device).c_str(), endpointId.c_str());
        }
        return hr;
    }

    HRESULT Clear(IPolicyConfig *policy, PCWSTR endpointId, PCWSTR clsid);

    HRESULT ClearAll(IMMDeviceEnumerator *enumerator, IPolicyConfig *policy, PCWSTR clsid)
    {
        CComPtr<IMMDeviceCollection> devices;
        HRESULT hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devices);
        if (FAILED(hr))
        {
            return hr;
        }

        UINT count = 0;
        devices->GetCount(&count);
        for (UINT i = 0; i < count && SUCCEEDED(hr); ++i)
        {
            CComPtr<IMMDevice> device;
            LPWSTR id = nullptr;
            if (SUCCEEDED(devices->Item(i, &device)) && SUCCEEDED(device->GetId(&id)))
            {
                wprintf(L"Endpoint: %s (%s)\n", FriendlyName(device).c_str(), id);
                hr = Clear(policy, id, clsid);
                CoTaskMemFree(id);
            }
        }
        return hr;
    }

    HRESULT List(IMMDeviceEnumerator *enumerator, IPolicyConfig *policy)
    {
        CComPtr<IMMDeviceCollection> devices;
        HRESULT hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devices);
        if (FAILED(hr))
        {
            return hr;
        }

        UINT count = 0;
        devices->GetCount(&count);
        for (UINT i = 0; i < count; ++i)
        {
            CComPtr<IMMDevice> device;
            LPWSTR id = nullptr;
            if (SUCCEEDED(devices->Item(i, &device)) && SUCCEEDED(device->GetId(&id)))
            {
                const std::wstring mfx = ReadModeEffect(policy, id);
                wprintf(L"%s\n  id:  %s\n  mfx: %s\n", FriendlyName(device).c_str(), id,
                        mfx.empty() ? L"(none)" : mfx.c_str());
                CoTaskMemFree(id);
            }
        }
        return S_OK;
    }

    HRESULT Set(IPolicyConfig *policy, PCWSTR endpointId, PCWSTR clsid)
    {
        const std::wstring existing = ReadModeEffect(policy, endpointId);
        if (!existing.empty() && _wcsicmp(existing.c_str(), clsid) != 0)
        {
            fwprintf(stderr, L"Endpoint already has mode effect %s; refusing to replace it.\n", existing.c_str());
            return E_ABORT;
        }

        PROPVARIANT value;
        HRESULT hr = InitPropVariantFromString(clsid, &value);
        if (SUCCEEDED(hr))
        {
            hr = policy->SetPropertyValue(endpointId, TRUE, kFxModeEffectClsid, &value);
            PropVariantClear(&value);
        }
        if (FAILED(hr))
        {
            return hr;
        }

        hr = InitPropVariantFromStringVector(kStreamingModes, ARRAYSIZE(kStreamingModes), &value);
        if (SUCCEEDED(hr))
        {
            hr = policy->SetPropertyValue(endpointId, TRUE, kMfxProcessingModesForStreaming, &value);
            PropVariantClear(&value);
        }
        return hr;
    }

    HRESULT Clear(IPolicyConfig *policy, PCWSTR endpointId, PCWSTR clsid)
    {
        const std::wstring existing = ReadModeEffect(policy, endpointId);
        if (_wcsicmp(existing.c_str(), clsid) != 0)
        {
            wprintf(L"Endpoint mode effect is not %s; nothing to clear.\n", clsid);
            return S_OK;
        }

        PROPVARIANT empty;
        PropVariantInit(&empty);
        HRESULT hr = policy->SetPropertyValue(endpointId, TRUE, kFxModeEffectClsid, &empty);
        if (SUCCEEDED(hr))
        {
            hr = policy->SetPropertyValue(endpointId, TRUE, kMfxProcessingModesForStreaming, &empty);
        }
        return hr;
    }
}

int wmain(int argc, wchar_t **argv)
{
    const std::wstring command = (argc >= 2) ? argv[1] : L"";
    if (command != L"list" && !((command == L"set" || command == L"clear") && argc >= 4))
    {
        fwprintf(stderr, L"usage: AecEndpointFx list | set <endpoint-id|default> <clsid> | clear <endpoint-id|default|all> <clsid>\n");
        return 2;
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
    {
        return 1;
    }

    HRESULT hr = S_OK;
    {
        CComPtr<IMMDeviceEnumerator> enumerator;
        CComPtr<IPolicyConfig> policy;
        hr = enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator));
        if (SUCCEEDED(hr))
        {
            hr = CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
                                  reinterpret_cast<void **>(&policy));
        }

        if (SUCCEEDED(hr) && command == L"list")
        {
            hr = List(enumerator, policy);
        }
        else if (SUCCEEDED(hr) && command == L"clear" && _wcsicmp(argv[2], L"all") == 0)
        {
            hr = ClearAll(enumerator, policy, argv[3]);
        }
        else if (SUCCEEDED(hr))
        {
            std::wstring endpointId;
            hr = ResolveEndpointId(enumerator, argv[2], endpointId);
            if (SUCCEEDED(hr))
            {
                hr = (command == L"set") ? Set(policy, endpointId.c_str(), argv[3])
                                         : Clear(policy, endpointId.c_str(), argv[3]);
            }
            if (SUCCEEDED(hr))
            {
                wprintf(L"%s: mode effect is now %s\n", command.c_str(),
                        ReadModeEffect(policy, endpointId.c_str()).c_str());
            }
        }
    }

    if (FAILED(hr))
    {
        fwprintf(stderr, L"%s failed: 0x%08lX\n", command.c_str(), static_cast<unsigned long>(hr));
    }
    CoUninitialize();
    return SUCCEEDED(hr) ? 0 : 1;
}
