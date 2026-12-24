#pragma once

#include <windows.h>
#include <atlbase.h>
#include <setupapi.h>
#include <string>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")

namespace EndpointFx
{
    inline constexpr wchar_t kApoClsid[] = L"{FFC5F744-2AE1-4761-8478-FCD65F3E09C7}";

    // Locate the present component's HKR, not an arbitrary (possibly stale) OEM INF.
    inline HRESULT OpenComponent(CRegKey &driver)
    {
        constexpr GUID apoClass = {0x5989fce8, 0x9cd0, 0x467d, {0x8a, 0x6a, 0x54, 0x19, 0xe3, 0x15, 0x29, 0xd4}};
        constexpr wchar_t prefix[] = L"SWD\\DRIVERENUM\\{BFDC3303-1859-401A-AF29-E7EBB8638968}#Aec3EffectPack&";
        HDEVINFO devices = SetupDiGetClassDevsW(&apoClass, L"SWD", nullptr, DIGCF_PRESENT);
        if (devices == INVALID_HANDLE_VALUE)
        {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        HRESULT hr = S_FALSE;
        SP_DEVINFO_DATA device = {};
        device.cbSize = sizeof(device);
        for (DWORD i = 0;; ++i)
        {
            if (!SetupDiEnumDeviceInfo(devices, i, &device))
            {
                const DWORD error = GetLastError();
                hr = error == ERROR_NO_MORE_ITEMS ? S_FALSE : HRESULT_FROM_WIN32(error);
                break;
            }
            wchar_t id[MAX_PATH] = {};
            if (!SetupDiGetDeviceInstanceIdW(devices, &device, id, ARRAYSIZE(id), nullptr))
            {
                hr = HRESULT_FROM_WIN32(GetLastError());
                break;
            }
            if (_wcsnicmp(id, prefix, ARRAYSIZE(prefix) - 1) != 0)
            {
                continue;
            }

            HKEY key = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
            if (key == INVALID_HANDLE_VALUE)
            {
                hr = HRESULT_FROM_WIN32(GetLastError());
                break;
            }
            driver.Attach(key);
            hr = S_OK;
            break;
        }
        SetupDiDestroyDeviceInfoList(devices);
        return hr;
    }

    inline constexpr wchar_t kGlobalCom[] =
        L"SOFTWARE\\Classes\\CLSID\\{FFC5F744-2AE1-4761-8478-FCD65F3E09C7}";
    inline constexpr wchar_t kGlobalApo[] =
        L"SOFTWARE\\Classes\\AudioEngine\\AudioProcessingObjects\\{FFC5F744-2AE1-4761-8478-FCD65F3E09C7}";

    struct Registration
    {
        bool apo = false;
        bool com = false;

        HRESULT Remove() const
        {
            HRESULT hr = S_FALSE;
            for (PCWSTR path : {com ? kGlobalCom : nullptr, apo ? kGlobalApo : nullptr})
            {
                if (!path) continue;
                const LSTATUS status = RegDeleteTreeW(HKEY_LOCAL_MACHINE, path);
                if (status == ERROR_SUCCESS)
                {
                    hr = S_OK;
                }
                else if (status != ERROR_FILE_NOT_FOUND)
                {
                    return HRESULT_FROM_WIN32(status);
                }
            }
            return hr;
        }

        // Only directly attached MFXs need machine-wide lookup. Copy both registrations
        // from the installed package so %13% always resolves to its DriverStore DLL.
        HRESULT Install()
        {
            CRegKey driver;
            HRESULT hr = OpenComponent(driver);
            if (hr != S_OK)
            {
                return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE);
            }
            const HRESULT metadata = Copy(driver, L"AudioEngine\\AudioProcessingObjects\\", kGlobalApo, apo);
            if (FAILED(metadata)) return metadata;
            const HRESULT clsid = Copy(driver, L"Classes\\CLSID\\", kGlobalCom, com);
            if (FAILED(clsid)) return clsid;
            hr = Copy(driver, L"Classes\\CLSID\\", kGlobalCom, com, L"\\InProcServer32");
            if (FAILED(hr)) return hr;
            return metadata == S_OK || clsid == S_OK || hr == S_OK ? S_OK : S_FALSE;
        }

    private:
        // Copy values only. Device-key ACLs must not be propagated to HKLM\Software\Classes.
        static HRESULT Copy(HKEY driver, PCWSTR prefix, PCWSTR path, bool &created, PCWSTR child = L"")
        {
            CRegKey source;
            LSTATUS status = source.Open(driver, (std::wstring(prefix) + kApoClsid + child).c_str(), KEY_READ);
            if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
            CRegKey target;
            DWORD disposition = 0;
            status = target.Create(HKEY_LOCAL_MACHINE, (std::wstring(path) + child).c_str(), nullptr,
                                   REG_OPTION_NON_VOLATILE, KEY_READ | KEY_WRITE, nullptr, &disposition);
            if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
            if (!*child) created = disposition == REG_CREATED_NEW_KEY;

            HRESULT hr = S_FALSE;
            for (DWORD i = 0;; ++i)
            {
                wchar_t name[128]{};
                BYTE data[2048]{};
                DWORD chars = ARRAYSIZE(name), size = sizeof(data), type = 0;
                status = RegEnumValueW(source, i, name, &chars, nullptr, &type, data, &size);
                if (status == ERROR_NO_MORE_ITEMS) return hr;
                if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);

                BYTE previous[sizeof(data)]{};
                DWORD prevSize = sizeof(previous), prevType = 0;
                status = RegQueryValueExW(target, name, nullptr, &prevType, previous, &prevSize);
                if (status == ERROR_SUCCESS && type == prevType && size == prevSize && memcmp(data, previous, size) == 0)
                {
                    continue;
                }
                if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) return HRESULT_FROM_WIN32(status);
                status = RegSetValueExW(target, name, 0, type, data, size);
                if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
                hr = S_OK;
            }
        }
    };
}
