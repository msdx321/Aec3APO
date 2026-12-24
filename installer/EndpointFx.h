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
#include <initguid.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>

#include <string>
#include <vector>

#include "ApoRegistration.h"
#include "EndpointBinding.h"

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
    inline constexpr PROPERTYKEY kCompositeModeEffectClsid = {kFxModeEffectClsid.fmtid, 14};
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
            return m_enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator));
        }

        HRESULT CheckPack(PCWSTR expectedVersion = nullptr)
        {
            CRegKey driver;
            const HRESULT hr = OpenComponent(driver);
            if (hr != S_OK)
            {
                return hr;
            }
            if (expectedVersion)
            {
                wchar_t version[64]{};
                ULONG length = ARRAYSIZE(version);
                const LSTATUS status = driver.QueryStringValue(L"DriverVersion", version, &length);
                if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
                if (wcscmp(version, expectedVersion) != 0) return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
            }
            CRegKey pack;
            const LSTATUS status = pack.Open(driver,
                L"EffectPackRegistration\\{A43EC9BC-48E4-44B1-BF2F-B88C9856E5D9}\\FxProperties", KEY_READ);
            return status == ERROR_FILE_NOT_FOUND ? S_FALSE : HRESULT_FROM_WIN32(status);
        }

        HRESULT ActiveCaptureEndpoints(std::vector<Endpoint> &endpoints, DWORD states = DEVICE_STATE_ACTIVE)
        {
            endpoints.clear();
            CComPtr<IMMDeviceCollection> devices;
            HRESULT hr = m_enumerator->EnumAudioEndpoints(eCapture, states, &devices);
            if (FAILED(hr))
            {
                return hr;
            }

            UINT count = 0;
            hr = devices->GetCount(&count);
            for (UINT i = 0; SUCCEEDED(hr) && i < count; ++i)
            {
                CComPtr<IMMDevice> device;
                hr = devices->Item(i, &device);
                if (SUCCEEDED(hr))
                {
                    Endpoint endpoint;
                    hr = Describe(device, endpoint);
                    if (SUCCEEDED(hr))
                    {
                        endpoints.push_back(endpoint);
                    }
                }
            }
            return hr;
        }

        // "default" selects the default communications capture endpoint.
        HRESULT ResolveEndpoint(PCWSTR requested, Endpoint &endpoint)
        {
            CComPtr<IMMDevice> device;
            HRESULT hr = (_wcsicmp(requested, L"default") == 0)
                             ? m_enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device)
                             : m_enumerator->GetDevice(requested, &device);
            if (FAILED(hr))
            {
                return hr;
            }
            CComQIPtr<IMMEndpoint> port(device);
            EDataFlow flow;
            if (!port || FAILED(port->GetDataFlow(&flow)) || flow != eCapture)
            {
                return E_INVALIDARG;
            }
            return Describe(device, endpoint);
        }

        HRESULT ReadModeEffect(PCWSTR endpointId, std::wstring &clsid)
        {
            Property effect;
            const HRESULT hr = Read(endpointId, kFxModeEffectClsid, VT_LPWSTR, effect);
            if (SUCCEEDED(hr))
            {
                clsid = effect.vt == VT_EMPTY ? L"" : effect.pwszVal;
            }
            return hr;
        }

        HRESULT ReadComposite(PCWSTR endpointId, std::vector<std::wstring> &clsids)
        {
            Property chain;
            const HRESULT hr = Read(endpointId, kCompositeModeEffectClsid, VT_VECTOR | VT_LPWSTR, chain);
            clsids.clear();
            if (SUCCEEDED(hr) && chain.vt != VT_EMPTY)
            {
                for (ULONG i = 0; i < chain.calpwstr.cElems; ++i)
                {
                    clsids.emplace_back(chain.calpwstr.pElems[i]);
                }
            }
            return hr;
        }

        HRESULT ReadDisabled(PCWSTR id, Property &value)
        {
            return Read(id, PKEY_AudioEndpoint_Disable_SysFx, VT_UI4, value);
        }

        HRESULT CheckTarget(PCWSTR id, PCWSTR clsid)
        {
            ModeProperties current;
            return Inspect(id, clsid, current);
        }

        HRESULT SetModeEffect(PCWSTR id, PCWSTR clsid)
        {
            Binding binding;
            HRESULT hr = Inspect(id, clsid, binding.original);
            if (FAILED(hr)) return hr;

            std::vector<std::wstring> previous;
            hr = AttachedIds(previous);
            if (FAILED(hr)) return hr;

            Binding saved;
            const HRESULT loaded = saved.Load(id);
            if (FAILED(loaded)) return loaded;
            const bool legacy = loaded == S_FALSE && binding.original.Is(clsid);
            if (loaded == S_OK && (!saved.applied.Is(clsid) ||
                !(saved.applied.effect == binding.original.effect) || !(saved.applied.modes == binding.original.modes)))
            {
                // A user or OEM changed the endpoint after installation.
                return E_ABORT;
            }

            hr = binding.applied.Initialize(clsid);
            if (FAILED(hr)) return hr;
            if (legacy)
            {
                // Old installers didn't save a snapshot. Only migrate their exact four-mode list.
                ModeProperties old;
                hr = old.Initialize(clsid, true);
                if (FAILED(hr)) return hr;
                if (!(old.modes == binding.original.modes)) return E_ABORT;
            }

            // A correctly registered MFX is still bypassed when the endpoint's
            // Audio enhancements switch is off. Change it only for direct opt-in.
            const bool enable = binding.original.disableEffects.vt == VT_UI4 &&
                                binding.original.disableEffects.ulVal == ENDPOINT_SYSFX_DISABLED;
            if (enable)
            {
                InitPropVariantFromUInt32(ENDPOINT_SYSFX_ENABLED, &binding.applied.disableEffects);
                if (loaded == S_OK && saved.applied.disableEffects.vt == VT_EMPTY)
                {
                    InitPropVariantFromUInt32(ENDPOINT_SYSFX_DISABLED, &saved.original.disableEffects);
                    InitPropVariantFromUInt32(ENDPOINT_SYSFX_ENABLED, &saved.applied.disableEffects);
                    hr = saved.Save(id);
                    if (FAILED(hr)) return hr;
                }
            }

            Registration created;
            const HRESULT registered = created.Install();
            hr = registered;
            if (SUCCEEDED(hr) && loaded == S_FALSE)
            {
                hr = binding.Save(id, legacy);
            }
            const bool savedNow = SUCCEEDED(hr) && loaded == S_FALSE;
            bool changed = false;
            if (SUCCEEDED(hr))
            {
                hr = Apply(id, binding.original, binding.applied.effect, binding.applied.modes,
                           enable ? binding.applied.disableEffects : binding.original.disableEffects);
                changed = hr == S_OK;
            }
            if (SUCCEEDED(hr))
            {
                // Keep the working endpoint until the new one has been verified.
                for (const auto &old : previous)
                {
                    if (_wcsicmp(old.c_str(), id) == 0) continue;
                    hr = Detach(old.c_str(), clsid);
                    if (FAILED(hr)) break;
                    changed = changed || hr == S_OK;
                }
            }
            if (FAILED(hr))
            {
                if (savedNow)
                {
                    if (changed)
                    {
                        const HRESULT rollback = Apply(id, binding.applied, binding.original.effect,
                                                       binding.original.modes, binding.original.disableEffects);
                        if (FAILED(rollback)) return rollback;
                    }
                    // A partial write or failed readback must keep its recovery record.
                    ModeProperties actual;
                    if (FAILED(ReadProperties(id, actual)) || !(actual.effect == binding.original.effect) ||
                        !(actual.modes == binding.original.modes) || !(actual.disableEffects == binding.original.disableEffects))
                    {
                        return hr;
                    }
                    const HRESULT forgotten = Binding::Forget(id);
                    if (FAILED(forgotten)) return forgotten;
                }
                const HRESULT cleanup = created.Remove();
                return FAILED(cleanup) ? cleanup : hr;
            }
            return changed || registered == S_OK ? S_OK : S_FALSE;
        }

        HRESULT ClearModeEffect(PCWSTR id, PCWSTR clsid)
        {
            if (_wcsicmp(clsid, kApoClsid) != 0) return E_INVALIDARG;
            std::vector<std::wstring> ids;
            HRESULT hr = AttachedIds(ids);
            if (FAILED(hr)) return hr;
            hr = Detach(id, clsid);
            if (FAILED(hr)) return hr;
            for (const auto &other : ids)
            {
                if (_wcsicmp(other.c_str(), id) != 0) return hr;
            }
            const HRESULT removed = Registration{true, true}.Remove();
            return removed == S_FALSE ? hr : removed;
        }

        HRESULT ClearModeEffectEverywhere(PCWSTR clsid, std::vector<Endpoint> *cleared = nullptr)
        {
            if (_wcsicmp(clsid, kApoClsid) != 0) return E_INVALIDARG;
            std::vector<std::wstring> ids;
            HRESULT hr = AttachedIds(ids);
            if (FAILED(hr)) return hr;
            bool changed = false;
            for (const auto &id : ids)
            {
                hr = Detach(id.c_str(), clsid);
                if (FAILED(hr)) return hr;
                if (hr == S_OK)
                {
                    changed = true;
                    if (cleared)
                    {
                        Endpoint endpoint{id, L"(disconnected)"};
                        ResolveEndpoint(id.c_str(), endpoint);
                        cleared->push_back(endpoint);
                    }
                }
            }
            hr = Registration{true, true}.Remove();
            return hr == S_FALSE && changed ? S_OK : hr;
        }

    private:
        HRESULT Read(PCWSTR id, const PROPERTYKEY &key, VARTYPE expected, Property &value)
        {
            if (!m_policy)
            {
                const HRESULT hr = CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
                                                    reinterpret_cast<void **>(&m_policy));
                if (FAILED(hr)) return hr;
            }

            const HRESULT hr = m_policy->GetPropertyValue(id, TRUE, key, &value);
            if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) return S_OK;
            if (FAILED(hr)) return hr;
            return value.vt == VT_EMPTY || value.vt == expected ? S_OK : DISP_E_TYPEMISMATCH;
        }

        HRESULT ReadProperties(PCWSTR id, ModeProperties &values)
        {
            HRESULT hr = Read(id, kFxModeEffectClsid, VT_LPWSTR, values.effect);
            if (FAILED(hr)) return hr;
            hr = Read(id, kMfxProcessingModesForStreaming, VT_VECTOR | VT_LPWSTR, values.modes);
            return FAILED(hr) ? hr : ReadDisabled(id, values.disableEffects);
        }

        HRESULT Inspect(PCWSTR id, PCWSTR clsid, ModeProperties &current)
        {
            if (_wcsicmp(clsid, kApoClsid) != 0) return E_INVALIDARG;
            CComPtr<IMMDevice> device;
            HRESULT hr = m_enumerator->GetDevice(id, &device);
            if (FAILED(hr)) return hr;
            CComQIPtr<IMMEndpoint> port(device);
            EDataFlow flow;
            DWORD state = 0;
            if (!port || FAILED(port->GetDataFlow(&flow)) || flow != eCapture ||
                FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE)
            {
                return E_INVALIDARG;
            }

            hr = ReadProperties(id, current);
            if (FAILED(hr)) return hr;
            if (current.effect.vt == VT_LPWSTR && *current.effect.pwszVal && !current.Is(clsid)) return E_ABORT;
            std::vector<std::wstring> composite;
            hr = ReadComposite(id, composite);
            if (FAILED(hr)) return hr;
            return composite.empty() ? S_OK : E_ABORT;
        }

        // New attachments have a durable ID, including unplugged endpoints. Scan for
        // pre-journal installs only when an older global registration actually exists.
        HRESULT AttachedIds(std::vector<std::wstring> &ids)
        {
            HRESULT hr = Binding::List(ids);
            if (FAILED(hr) || !ids.empty()) return hr;
            CRegKey legacy;
            const LSTATUS status = legacy.Open(HKEY_LOCAL_MACHINE, kGlobalCom, KEY_READ);
            if (status == ERROR_FILE_NOT_FOUND) return S_OK;
            if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);

            std::vector<Endpoint> endpoints;
            hr = ActiveCaptureEndpoints(endpoints, DEVICE_STATEMASK_ALL);
            if (FAILED(hr)) return hr;
            for (const auto &endpoint : endpoints)
            {
                std::wstring effect;
                hr = ReadModeEffect(endpoint.id.c_str(), effect);
                if (FAILED(hr)) return hr;
                if (_wcsicmp(effect.c_str(), kApoClsid) == 0) ids.push_back(endpoint.id);
            }
            return S_OK;
        }

        HRESULT Detach(PCWSTR id, PCWSTR clsid)
        {
            ModeProperties current;
            HRESULT hr = ReadProperties(id, current);
            if (FAILED(hr)) return hr;
            Binding binding;
            const HRESULT loaded = binding.Load(id);
            if (FAILED(loaded)) return loaded;
            if (loaded == S_FALSE)
            {
                if (!current.Is(clsid)) return S_FALSE;
                hr = binding.applied.Initialize(clsid, true);
                if (FAILED(hr)) return hr;
            }
            if (!binding.applied.Is(clsid)) return E_ABORT;
            if (current.Is(clsid) || current.effect == binding.original.effect)
            {
                // A changed mode list belongs to the new owner. Never restore over it.
                Property &modes = current.modes == binding.applied.modes ? binding.original.modes : current.modes;
                Property &disabled = binding.applied.disableEffects.vt == VT_UI4 &&
                                     SameSwitch(current.disableEffects, binding.applied.disableEffects)
                                         ? binding.original.disableEffects : current.disableEffects;
                hr = Apply(id, current, binding.original.effect, modes, disabled);
                if (FAILED(hr)) return hr;
            }
            else
            {
                hr = S_FALSE;
            }
            if (loaded == S_OK)
            {
                const HRESULT forgotten = Binding::Forget(id);
                if (FAILED(forgotten)) return forgotten;
            }
            return hr;
        }

        // The endpoint builder may drop an explicit ENABLED value on restart.
        // An absent switch has the same meaning and must still be restored on detach.
        static bool SameSwitch(const Property &a, const Property &b)
        {
            return (a.vt == VT_EMPTY ? ENDPOINT_SYSFX_ENABLED : a.ulVal) ==
                   (b.vt == VT_EMPTY ? ENDPOINT_SYSFX_ENABLED : b.ulVal);
        }

        HRESULT Apply(PCWSTR id, ModeProperties &before, Property &effect, Property &modes,
                      Property &disabled)
        {
            const bool setModes = !(before.modes == modes);
            const bool setEffect = !(before.effect == effect);
            const bool setSwitch = !SameSwitch(before.disableEffects, disabled);
            if (!setModes && !setEffect && !setSwitch) return S_FALSE;

            HRESULT hr = S_OK;
            if (setModes)
            {
                hr = m_policy->SetPropertyValue(id, TRUE, kMfxProcessingModesForStreaming, &modes);
            }
            if (SUCCEEDED(hr) && setEffect)
            {
                hr = m_policy->SetPropertyValue(id, TRUE, kFxModeEffectClsid, &effect);
            }
            if (SUCCEEDED(hr) && setSwitch)
            {
                hr = m_policy->SetPropertyValue(id, TRUE, PKEY_AudioEndpoint_Disable_SysFx, &disabled);
            }
            ModeProperties after;
            const HRESULT read = ReadProperties(id, after);
            if (SUCCEEDED(hr) && SUCCEEDED(read) && after.effect == effect && after.modes == modes &&
                SameSwitch(after.disableEffects, disabled))
            {
                return S_OK;
            }

            if (setSwitch && SUCCEEDED(read) && SameSwitch(after.disableEffects, disabled))
            {
                m_policy->SetPropertyValue(id, TRUE, PKEY_AudioEndpoint_Disable_SysFx, &before.disableEffects);
            }
            if (setEffect && after.effect == effect)
            {
                m_policy->SetPropertyValue(id, TRUE, kFxModeEffectClsid, &before.effect);
            }
            if (setModes && after.modes == modes)
            {
                m_policy->SetPropertyValue(id, TRUE, kMfxProcessingModesForStreaming, &before.modes);
            }
            if (FAILED(hr)) return hr;
            return FAILED(read) ? read : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        }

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
