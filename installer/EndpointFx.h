//
// EndpointFx.h
//
// Attaches an APO to a capture endpoint as its mode effect (MFX), or detaches it, by
// writing the endpoint's FX property store. The FX store is owned by the audio
// endpoint builder, so it is written through the policy config interface the Sound
// control panel uses rather than the registry. Shared by AecEndpointFx and the setup
// program.
//

#pragma once

#include <windows.h>
#include <atlbase.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>

#include <string>
#include <vector>

namespace EndpointFx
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

    inline constexpr CLSID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

    // From audioenginebaseapo.h; defined locally so callers need no WDK headers.
    inline constexpr PROPERTYKEY kFxModeEffectClsid = {{0xD04E05A6, 0x594B, 0x4fb6, {0xA8, 0x0D, 0x01, 0xAF, 0x5E, 0xED, 0x7D, 0x1D}}, 6};
    inline constexpr PROPERTYKEY kMfxProcessingModesForStreaming = {{0xD3993A3F, 0x99C2, 0x4402, {0xB5, 0xEC, 0xA9, 0x2A, 0x03, 0x67, 0x66, 0x4B}}, 6};

    struct Endpoint
    {
        std::wstring id;
        std::wstring name;
    };

    // Owns the COM objects needed to read and write capture endpoint FX properties.
    // COM must already be initialized on the calling thread.
    class Session
    {
    public:
        HRESULT Open()
        {
            HRESULT hr = m_enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator));
            if (SUCCEEDED(hr))
            {
                hr = CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
                                      reinterpret_cast<void **>(&m_policy));
            }
            return hr;
        }

        HRESULT ActiveCaptureEndpoints(std::vector<Endpoint> &endpoints)
        {
            endpoints.clear();
            CComPtr<IMMDeviceCollection> devices;
            HRESULT hr = m_enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devices);
            if (FAILED(hr))
            {
                return hr;
            }

            UINT count = 0;
            devices->GetCount(&count);
            for (UINT i = 0; i < count; ++i)
            {
                CComPtr<IMMDevice> device;
                if (SUCCEEDED(devices->Item(i, &device)))
                {
                    Endpoint endpoint;
                    if (SUCCEEDED(Describe(device, endpoint)))
                    {
                        endpoints.push_back(endpoint);
                    }
                }
            }
            return S_OK;
        }

        // "default" selects the default communications capture endpoint.
        HRESULT ResolveEndpoint(PCWSTR requested, Endpoint &endpoint)
        {
            CComPtr<IMMDevice> device;
            HRESULT hr = (_wcsicmp(requested, L"default") == 0)
                             ? m_enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device)
                             : m_enumerator->GetDevice(requested, &device);
            return SUCCEEDED(hr) ? Describe(device, endpoint) : hr;
        }

        std::wstring ReadModeEffect(PCWSTR endpointId)
        {
            PROPVARIANT value;
            PropVariantInit(&value);
            std::wstring clsid;
            if (SUCCEEDED(m_policy->GetPropertyValue(endpointId, TRUE, kFxModeEffectClsid, &value)) &&
                value.vt == VT_LPWSTR)
            {
                clsid = value.pwszVal;
            }
            PropVariantClear(&value);
            return clsid;
        }

        // Fails with E_ABORT rather than replace another APO's mode effect.
        HRESULT SetModeEffect(PCWSTR endpointId, PCWSTR clsid)
        {
            const std::wstring existing = ReadModeEffect(endpointId);
            if (!existing.empty() && _wcsicmp(existing.c_str(), clsid) != 0)
            {
                return E_ABORT;
            }

            PROPVARIANT value;
            HRESULT hr = InitPropVariantFromString(clsid, &value);
            if (SUCCEEDED(hr))
            {
                hr = m_policy->SetPropertyValue(endpointId, TRUE, kFxModeEffectClsid, &value);
                PropVariantClear(&value);
            }
            if (FAILED(hr))
            {
                return hr;
            }

            PCWSTR modes[] = {
                L"{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}", // AUDIO_SIGNALPROCESSINGMODE_DEFAULT
                L"{98951333-B9CD-48B1-A0A3-FF40682D73F7}", // AUDIO_SIGNALPROCESSINGMODE_COMMUNICATIONS
                L"{FC1CFC9B-B9D6-4CFA-B5E0-4BB2166878B2}", // AUDIO_SIGNALPROCESSINGMODE_SPEECH
                L"{9E90EA20-B493-4FD1-A1A8-7E1361A956CF}", // AUDIO_SIGNALPROCESSINGMODE_RAW
            };
            hr = InitPropVariantFromStringVector(modes, ARRAYSIZE(modes), &value);
            if (SUCCEEDED(hr))
            {
                hr = m_policy->SetPropertyValue(endpointId, TRUE, kMfxProcessingModesForStreaming, &value);
                PropVariantClear(&value);
            }
            return hr;
        }

        // Returns S_FALSE when the endpoint's mode effect is not clsid, so nothing changed.
        HRESULT ClearModeEffect(PCWSTR endpointId, PCWSTR clsid)
        {
            if (_wcsicmp(ReadModeEffect(endpointId).c_str(), clsid) != 0)
            {
                return S_FALSE;
            }

            PROPVARIANT empty;
            PropVariantInit(&empty);
            HRESULT hr = m_policy->SetPropertyValue(endpointId, TRUE, kFxModeEffectClsid, &empty);
            if (SUCCEEDED(hr))
            {
                hr = m_policy->SetPropertyValue(endpointId, TRUE, kMfxProcessingModesForStreaming, &empty);
            }
            return hr;
        }

        // Detaches clsid from every active capture endpoint; cleared receives the ones changed.
        HRESULT ClearModeEffectEverywhere(PCWSTR clsid, std::vector<Endpoint> *cleared = nullptr)
        {
            std::vector<Endpoint> endpoints;
            HRESULT hr = ActiveCaptureEndpoints(endpoints);
            for (const Endpoint &endpoint : endpoints)
            {
                if (FAILED(hr))
                {
                    break;
                }
                hr = ClearModeEffect(endpoint.id.c_str(), clsid);
                if (hr == S_OK && cleared != nullptr)
                {
                    cleared->push_back(endpoint);
                }
            }
            return FAILED(hr) ? hr : S_OK;
        }

    private:
        static HRESULT Describe(IMMDevice *device, Endpoint &endpoint)
        {
            LPWSTR id = nullptr;
            HRESULT hr = device->GetId(&id);
            if (FAILED(hr))
            {
                return hr;
            }
            endpoint.id = id;
            CoTaskMemFree(id);

            endpoint.name = L"(unknown)";
            CComPtr<IPropertyStore> store;
            PROPVARIANT value;
            PropVariantInit(&value);
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) &&
                SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
            {
                endpoint.name = value.pwszVal;
            }
            PropVariantClear(&value);
            return S_OK;
        }

        CComPtr<IMMDeviceEnumerator> m_enumerator;
        CComPtr<IPolicyConfig> m_policy;
    };
}
