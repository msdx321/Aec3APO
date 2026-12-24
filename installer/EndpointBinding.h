#pragma once

#include <windows.h>
#include <atlbase.h>
#include <propvarutil.h>
#include <propsys.h>

#include <string>
#include <vector>

namespace EndpointFx
{
    // Keep the original and applied pair together in one registry value per
    // endpoint. The serialized store preserves missing properties and their types.
    inline constexpr wchar_t kBindings[] = L"SOFTWARE\\msdx321\\Aec3Apo\\Bindings";

    struct Property : PROPVARIANT
    {
        Property() { PropVariantInit(this); }
        ~Property() { PropVariantClear(this); }
        Property(const Property &) = delete;
        Property &operator=(const Property &) = delete;

        bool operator==(const Property &other) const
        {
            if (vt != other.vt)
            {
                return false;
            }
            if (vt == VT_UI4) return ulVal == other.ulVal;
            if (vt == VT_LPWSTR)
            {
                return _wcsicmp(pwszVal, other.pwszVal) == 0;
            }
            if (vt == (VT_VECTOR | VT_LPWSTR))
            {
                if (calpwstr.cElems != other.calpwstr.cElems)
                {
                    return false;
                }
                for (ULONG i = 0; i < calpwstr.cElems; ++i)
                {
                    if (_wcsicmp(calpwstr.pElems[i], other.calpwstr.pElems[i]) != 0)
                    {
                        return false;
                    }
                }
                return true;
            }
            return vt == VT_EMPTY;
        }
    };

    struct ModeProperties
    {
        Property effect;
        Property modes;
        Property disableEffects;

        bool Is(PCWSTR clsid) const
        {
            return effect.vt == VT_LPWSTR && _wcsicmp(effect.pwszVal, clsid) == 0;
        }

        HRESULT Initialize(PCWSTR clsid, bool legacy = false)
        {
            PCWSTR ids[] = {
                L"{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}", // Default
                L"{98951333-B9CD-48B1-A0A3-FF40682D73F7}", // Communications
                L"{FC1CFC9B-B9D6-4CFA-B5E0-4BB2166878B2}", // Speech
                L"{9E90EA20-B493-4FD1-A1A8-7E1361A956CF}", // RAW, legacy cleanup only
            };
            const HRESULT hr = InitPropVariantFromString(clsid, &effect);
            return FAILED(hr) ? hr : InitPropVariantFromStringVector(ids, legacy ? 4 : 3, &modes);
        }
    };

    struct Binding
    {
        ModeProperties original;
        ModeProperties applied;

        HRESULT Load(PCWSTR id)
        {
            DWORD size = 0;
            LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE, kBindings, id, RRF_RT_REG_BINARY, nullptr, nullptr, &size);
            if (status == ERROR_FILE_NOT_FOUND)
            {
                return S_FALSE;
            }
            if (status != ERROR_SUCCESS)
            {
                return HRESULT_FROM_WIN32(status);
            }
            if (size == 0) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            std::vector<BYTE> bytes(size);
            status = RegGetValueW(HKEY_LOCAL_MACHINE, kBindings, id, RRF_RT_REG_BINARY, nullptr, bytes.data(), &size);
            if (status != ERROR_SUCCESS)
            {
                return HRESULT_FROM_WIN32(status);
            }
            return Serialize(id, original, reinterpret_cast<PCUSERIALIZEDPROPSTORAGE>(bytes.data()), size);
        }

        HRESULT Save(PCWSTR id, bool legacy = false)
        {
            ModeProperties empty;
            if (legacy && original.disableEffects.vt == VT_UI4)
                InitPropVariantFromUInt32(original.disableEffects.ulVal, &empty.disableEffects);
            return Serialize(id, legacy ? empty : original, nullptr, 0);
        }

        static HRESULT Forget(PCWSTR id)
        {
            const LSTATUS status = RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, kBindings, id);
            return status == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(status);
        }

        static HRESULT List(std::vector<std::wstring> &ids)
        {
            CRegKey key;
            LSTATUS status = key.Open(HKEY_LOCAL_MACHINE, kBindings, KEY_READ);
            if (status == ERROR_FILE_NOT_FOUND)
            {
                return S_OK;
            }
            if (status != ERROR_SUCCESS)
            {
                return HRESULT_FROM_WIN32(status);
            }
            DWORD maxLength = 0;
            status = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                      &maxLength, nullptr, nullptr, nullptr);
            if (status != ERROR_SUCCESS)
            {
                return HRESULT_FROM_WIN32(status);
            }
            std::vector<wchar_t> name(maxLength + 1);
            for (DWORD i = 0;; ++i)
            {
                DWORD length = maxLength + 1;
                status = RegEnumValueW(key, i, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
                if (status != ERROR_SUCCESS)
                {
                    return status == ERROR_NO_MORE_ITEMS ? S_OK : HRESULT_FROM_WIN32(status);
                }
                ids.emplace_back(name.data(), length);
            }
        }

    private:
        HRESULT Serialize(PCWSTR id, ModeProperties &before, PCUSERIALIZEDPROPSTORAGE data, DWORD size)
        {
            CComPtr<IPropertyStore> store;
            HRESULT hr = PSCreateMemoryPropertyStore(IID_PPV_ARGS(&store));
            if (FAILED(hr))
            {
                return hr;
            }
            CComQIPtr<IPersistSerializedPropStorage> storage(store);
            if (!storage)
            {
                return E_NOINTERFACE;
            }
            if (data)
            {
                hr = storage->SetPropertyStorage(data, size);
                if (FAILED(hr))
                {
                    return hr;
                }
            }

            PROPERTYKEY key = {{0xffc5f744, 0x2ae1, 0x4761, {0x84, 0x78, 0xfc, 0xd6, 0x5f, 0x3e, 0x09, 0xc7}}, 2};
            for (Property *property : {&before.effect, &before.modes, &applied.effect, &applied.modes,
                                       &before.disableEffects, &applied.disableEffects})
            {
                hr = data ? store->GetValue(key, property) : store->SetValue(key, *property);
                if (FAILED(hr))
                {
                    return hr;
                }
                ++key.pid;
            }
            if (data)
            {
                return (original.effect.vt == VT_EMPTY || original.effect.vt == VT_LPWSTR) &&
                       (original.modes.vt == VT_EMPTY || original.modes.vt == (VT_VECTOR | VT_LPWSTR)) &&
                       (original.disableEffects.vt == VT_EMPTY || original.disableEffects.vt == VT_UI4) &&
                       (applied.disableEffects.vt == VT_EMPTY || applied.disableEffects.vt == VT_UI4) &&
                       applied.effect.vt == VT_LPWSTR && applied.modes.vt == (VT_VECTOR | VT_LPWSTR)
                           ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }

            SERIALIZEDPROPSTORAGE *serialized = nullptr;
            hr = storage->GetPropertyStorage(&serialized, &size);
            if (FAILED(hr))
            {
                return hr;
            }
            CRegKey target;
            LSTATUS status = target.Create(HKEY_LOCAL_MACHINE, kBindings);
            if (status == ERROR_SUCCESS)
            {
                status = target.SetBinaryValue(id, serialized, size);
            }
            CoTaskMemFree(serialized);
            return HRESULT_FROM_WIN32(status);
        }
    };
}
