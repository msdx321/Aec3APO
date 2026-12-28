//
// Aec3ApoSetup.cpp
//
// Self-contained installer for the Aec3Apo driver package. The signed package (INFs,
// catalog, DLL) and the public test certificate are embedded as resources.
//
// Usage:
//   Aec3ApoSetup.exe                 interactive install
//   Aec3ApoSetup.exe /uninstall      interactive uninstall
//   Aec3ApoSetup.exe ... /quiet      no UI; the result is the exit code
//   Aec3ApoSetup.exe ... /attach     also attach the APO to the default communications
//                                    microphone
//   Aec3ApoSetup.exe /endpoint <id>   attach to a specific capture endpoint
//
// Exit codes: 0 success, 3010 success but a reboot is required, 1602 cancelled,
// 1603 failed, 1604 installed but attachment or verification failed. Details are logged to %TEMP%\Aec3ApoSetup.log.
//

#include <windows.h>
#include <commctrl.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <wincrypt.h>
#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "../EndpointFx.h"
#include "../StreamEffects.h"
#include "resource.h"

namespace
{
    constexpr wchar_t kProductName[] = L"Aec3Apo";
    constexpr wchar_t kPublisher[] = L"msdx321";
    constexpr wchar_t kUninstallKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Aec3Apo";
    constexpr wchar_t kComponentInf[] = L"aec3apo_component.inf";
    constexpr wchar_t kExtensionInf[] = L"aec3apo_extension.inf";
    constexpr wchar_t kSetupExeName[] = L"Aec3ApoSetup.exe";
    constexpr wchar_t kSettingsExeName[] = L"Aec3ApoSettings.exe";
    constexpr wchar_t kProtocolKey[] = L"SOFTWARE\\Classes\\aec3apo";
    constexpr wchar_t kCommandKey[] = L"SOFTWARE\\Classes\\aec3apo\\shell\\open\\command";

    constexpr int kExitAttachmentFailed = 1604;
    constexpr int kExitSuccess = 0;
    constexpr int kExitRebootRequired = 3010;
    constexpr int kExitCancelled = 1602;
    constexpr int kExitFailed = 1603;

    struct PayloadFile
    {
        int resourceId;
        const wchar_t *fileName;
    };

    constexpr PayloadFile kPayload[] = {
        {IDR_PAYLOAD_DIAGNOSTICS, L"AecEndpointFx.exe"},
        {IDR_PAYLOAD_SETTINGS, kSettingsExeName},
        {IDR_SETTINGS_BOOTSTRAP, L"Microsoft.WindowsAppRuntime.Bootstrap.dll"},
        {IDR_SETTINGS_PRI, L"Aec3ApoSettings.pri"},
        {IDR_SETTINGS_APP, L"App.xbf"},
        {IDR_SETTINGS_WINDOW, L"MainWindow.xbf"},
        {IDR_PAYLOAD_COMPONENT_INF, kComponentInf},
        {IDR_PAYLOAD_EXTENSION_INF, kExtensionInf},
        {IDR_PAYLOAD_CATALOG, L"aec3apo.cat"},
        {IDR_PAYLOAD_DLL, L"AecApo.dll"},
        {IDR_PAYLOAD_CERTIFICATE, L"aec3apo_test.cer"},
    };

    // --- Logging ---------------------------------------------------------------

    class Log
    {
    public:
        void Open()
        {
            wchar_t temp[MAX_PATH] = {};
            GetTempPathW(MAX_PATH, temp);
            m_path = std::wstring(temp) + L"Aec3ApoSetup.log";
            _wfopen_s(&m_file, m_path.c_str(), L"a, ccs=UTF-8");
        }

        void Write(const wchar_t *format, ...)
        {
            if (m_file == nullptr)
            {
                return;
            }
            SYSTEMTIME now = {};
            GetLocalTime(&now);
            fwprintf(m_file, L"%04u-%02u-%02u %02u:%02u:%02u  ", now.wYear, now.wMonth, now.wDay, now.wHour,
                     now.wMinute, now.wSecond);
            va_list args;
            va_start(args, format);
            vfwprintf(m_file, format, args);
            va_end(args);
            fputwc(L'\n', m_file);
            fflush(m_file);
        }

        const std::wstring &Path() const { return m_path; }

    private:
        FILE *m_file = nullptr;
        std::wstring m_path;
    };

    Log g_log;

    HRESULT LastErrorHr()
    {
        const DWORD error = GetLastError();
        return error == ERROR_SUCCESS ? E_FAIL : HRESULT_FROM_WIN32(error);
    }

    // --- Paths and payload -----------------------------------------------------

    std::wstring ProgramFilesDir()
    {
        PWSTR path = nullptr;
        std::wstring result = L"C:\\Program Files";
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &path)))
        {
            result = path;
        }
        CoTaskMemFree(path);
        return result;
    }

    std::wstring InstallDir() { return ProgramFilesDir() + L"\\" + kProductName; }
    std::wstring PackageDir() { return InstallDir() + L"\\Package"; }

    std::wstring SelfPath()
    {
        std::wstring path(MAX_PATH, L'\0');
        for (;;)
        {
            const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            if (length < path.size())
            {
                path.resize(length);
                return path;
            }
            path.resize(path.size() * 2);
        }
    }

    HRESULT ExtractPayload(const std::wstring &directory)
    {
        const int created = SHCreateDirectoryExW(nullptr, directory.c_str(), nullptr);
        if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS)
        {
            return HRESULT_FROM_WIN32(created);
        }

        for (const PayloadFile &file : kPayload)
        {
            HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(file.resourceId), RT_RCDATA);
            HGLOBAL loaded = resource ? LoadResource(nullptr, resource) : nullptr;
            const void *data = loaded ? LockResource(loaded) : nullptr;
            const DWORD size = resource ? SizeofResource(nullptr, resource) : 0;
            if (data == nullptr || size == 0)
            {
                g_log.Write(L"Payload resource %d (%s) is missing", file.resourceId, file.fileName);
                return HRESULT_FROM_WIN32(ERROR_RESOURCE_DATA_NOT_FOUND);
            }

            const std::wstring target = directory + L"\\" + file.fileName;
            HANDLE handle = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return LastErrorHr();
            }
            DWORD written = 0;
            const BOOL ok = WriteFile(handle, data, size, &written, nullptr);
            const HRESULT hr = (ok && written == size) ? S_OK : LastErrorHr();
            CloseHandle(handle);
            if (FAILED(hr))
            {
                return hr;
            }
        }
        return S_OK;
    }

    std::vector<BYTE> ReadFileBytes(const std::wstring &path)
    {
        std::vector<BYTE> bytes;
        HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
        {
            return bytes;
        }
        LARGE_INTEGER size = {};
        if (GetFileSizeEx(handle, &size) && size.QuadPart > 0 && size.QuadPart < (16 * 1024 * 1024))
        {
            bytes.resize(static_cast<size_t>(size.QuadPart));
            DWORD read = 0;
            if (!ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size())
            {
                bytes.clear();
            }
        }
        CloseHandle(handle);
        return bytes;
    }

    // --- INF metadata ------------------------------------------------------------

    struct PackageInfo
    {
        std::wstring extensionId;   // {GUID} from the extension INF
        std::wstring apoClsid;      // {GUID} of the MFX APO from the component INF
        std::wstring componentVersion;
        std::wstring extensionVersion;
    };

    std::wstring InfString(HINF inf, const wchar_t *section, const wchar_t *key, DWORD field)
    {
        INFCONTEXT context = {};
        wchar_t buffer[512] = {};
        if (SetupFindFirstLineW(inf, section, key, &context) &&
            SetupGetStringFieldW(&context, field, buffer, ARRAYSIZE(buffer), nullptr))
        {
            return buffer;
        }
        return {};
    }

    HRESULT ReadPackageInfo(const std::wstring &directory, PackageInfo &info)
    {
        const std::wstring componentPath = directory + L"\\" + kComponentInf;
        const std::wstring extensionPath = directory + L"\\" + kExtensionInf;
        HINF component = SetupOpenInfFileW(componentPath.c_str(), nullptr, INF_STYLE_WIN4, nullptr);
        HINF extension = SetupOpenInfFileW(extensionPath.c_str(), nullptr, INF_STYLE_WIN4, nullptr);
        if (component == INVALID_HANDLE_VALUE || extension == INVALID_HANDLE_VALUE)
        {
            const HRESULT hr = LastErrorHr();
            if (component != INVALID_HANDLE_VALUE) SetupCloseInfFile(component);
            if (extension != INVALID_HANDLE_VALUE) SetupCloseInfFile(extension);
            return hr;
        }

        info.apoClsid = InfString(component, L"Strings", L"AEC_EFFECTPACK_FX_MODE_CLSID", 1);
        info.componentVersion = InfString(component, L"Version", L"DriverVer", 2);
        info.extensionId = InfString(extension, L"Version", L"ExtensionId", 1);
        info.extensionVersion = InfString(extension, L"Version", L"DriverVer", 2);
        SetupCloseInfFile(component);
        SetupCloseInfFile(extension);

        if (info.apoClsid.empty() || info.extensionId.empty() || info.componentVersion.empty())
        {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        return S_OK;
    }

    // --- Driver store ---------------------------------------------------------------

    struct InstalledInf
    {
        std::wstring publishedName; // oemNN.inf
        std::wstring path;          // %windir%\INF\oemNN.inf
        std::wstring originalName;
        std::wstring version;
    };

    // Lists every published copy of our component and extension INFs in the driver store.
    std::vector<InstalledInf> FindInstalledInfs()
    {
        std::vector<InstalledInf> result;
        wchar_t windows[MAX_PATH] = {};
        GetWindowsDirectoryW(windows, MAX_PATH);
        const std::wstring infDir = std::wstring(windows) + L"\\INF\\";

        WIN32_FIND_DATAW found = {};
        HANDLE search = FindFirstFileW((infDir + L"oem*.inf").c_str(), &found);
        if (search == INVALID_HANDLE_VALUE)
        {
            return result;
        }
        do
        {
            const std::wstring path = infDir + found.cFileName;
            DWORD size = 0;
            if (!SetupGetInfInformationW(path.c_str(), INFINFO_INF_NAME_IS_ABSOLUTE, nullptr, 0, &size) || size == 0)
            {
                continue;
            }
            std::vector<BYTE> buffer(size);
            auto *information = reinterpret_cast<PSP_INF_INFORMATION>(buffer.data());
            if (!SetupGetInfInformationW(path.c_str(), INFINFO_INF_NAME_IS_ABSOLUTE, information, size, nullptr))
            {
                continue;
            }

            SP_ORIGINAL_FILE_INFO_W original = {};
            original.cbSize = sizeof(original);
            if (!SetupQueryInfOriginalFileInformationW(information, 0, nullptr, &original))
            {
                continue;
            }
            const bool ours = _wcsicmp(original.OriginalInfName, kComponentInf) == 0 ||
                              _wcsicmp(original.OriginalInfName, kExtensionInf) == 0;
            wchar_t provider[128] = {};
            SetupQueryInfVersionInformationW(information, 0, L"Provider", provider, ARRAYSIZE(provider), nullptr);
            if (!ours || _wcsicmp(provider, kPublisher) != 0)
            {
                continue;
            }

            // SetupQueryInfVersionInformation returns only the date field of DriverVer.
            std::wstring version;
            HINF inf = SetupOpenInfFileW(path.c_str(), nullptr, INF_STYLE_WIN4, nullptr);
            if (inf != INVALID_HANDLE_VALUE)
            {
                version = InfString(inf, L"Version", L"DriverVer", 2);
                SetupCloseInfFile(inf);
            }

            result.push_back({found.cFileName, path, original.OriginalInfName, version});
        } while (FindNextFileW(search, &found));
        FindClose(search);
        return result;
    }

    HRESULT InstallInf(const std::wstring &path, bool &rebootRequired)
    {
        BOOL needReboot = FALSE;
        if (!DiInstallDriverW(nullptr, path.c_str(), 0, &needReboot))
        {
            const DWORD error = GetLastError();
            // ERROR_NO_MORE_ITEMS: the package is staged but no device needed it (already current).
            if (error != ERROR_NO_MORE_ITEMS)
            {
                g_log.Write(L"DiInstallDriver(%s) failed: %lu", path.c_str(), error);
                return HRESULT_FROM_WIN32(error);
            }
        }
        rebootRequired = rebootRequired || needReboot;
        g_log.Write(L"Installed %s%s", path.c_str(), needReboot ? L" (reboot required)" : L"");
        return S_OK;
    }

    // Uninstalls the package from its devices and removes it from the driver store.
    HRESULT RemoveInstalledInf(const InstalledInf &inf, bool &rebootRequired)
    {
        BOOL needReboot = FALSE;
        if (DiUninstallDriverW(nullptr, inf.path.c_str(), 0, &needReboot))
        {
            rebootRequired = rebootRequired || needReboot;
            g_log.Write(L"Removed driver package %s (%s %s)", inf.publishedName.c_str(), inf.originalName.c_str(),
                        inf.version.c_str());
            return S_OK;
        }
        const HRESULT hr = LastErrorHr();
        g_log.Write(L"Could not remove driver package %s: 0x%08lX", inf.publishedName.c_str(), hr);
        return hr;
    }

    // --- Effect pack devices -----------------------------------------------------------

    // Removes the software component devices our extension created. With presentToo false
    // only disconnected leftovers (for example from a renamed component) are removed;
    // they still register the effect pack and stop the endpoint builder from offering it.
    HRESULT RemoveEffectPackDevices(const std::wstring &extensionId, bool presentToo, bool &rebootRequired)
    {
        const std::wstring prefix = L"SWD\\DRIVERENUM\\" + extensionId + L"#";
        HDEVINFO devices = SetupDiGetClassDevsW(nullptr, L"SWD", nullptr, DIGCF_ALLCLASSES);
        if (devices == INVALID_HANDLE_VALUE)
        {
            return LastErrorHr();
        }

        HRESULT hr = S_OK;
        SP_DEVINFO_DATA device = {};
        device.cbSize = sizeof(device);
        for (DWORD index = 0; SetupDiEnumDeviceInfo(devices, index, &device); ++index)
        {
            wchar_t instanceId[MAX_DEVICE_ID_LEN] = {};
            if (!SetupDiGetDeviceInstanceIdW(devices, &device, instanceId, ARRAYSIZE(instanceId), nullptr) ||
                _wcsnicmp(instanceId, prefix.c_str(), prefix.size()) != 0)
            {
                continue;
            }

            ULONG status = 0;
            ULONG problem = 0;
            const bool present = CM_Get_DevNode_Status(&status, &problem, device.DevInst, 0) == CR_SUCCESS;
            if (present && !presentToo)
            {
                continue;
            }

            BOOL needReboot = FALSE;
            if (DiUninstallDevice(nullptr, devices, &device, 0, &needReboot))
            {
                rebootRequired = rebootRequired || needReboot;
                g_log.Write(L"Removed %s device %s", present ? L"effect pack" : L"stale effect pack", instanceId);
            }
            else
            {
                hr = LastErrorHr();
                g_log.Write(L"Could not remove device %s: 0x%08lX", instanceId, hr);
            }
        }
        if (GetLastError() != ERROR_NO_MORE_ITEMS) hr = LastErrorHr();
        SetupDiDestroyDeviceInfoList(devices);
        return hr;
    }

    // --- Certificate ------------------------------------------------------------------------

    std::wstring Thumbprint(PCCERT_CONTEXT certificate)
    {
        BYTE hash[20] = {};
        DWORD size = sizeof(hash);
        std::wstring hex;
        if (CertGetCertificateContextProperty(certificate, CERT_SHA1_HASH_PROP_ID, hash, &size))
        {
            wchar_t digits[3] = {};
            for (DWORD i = 0; i < size; ++i)
            {
                swprintf_s(digits, L"%02X", hash[i]);
                hex += digits;
            }
        }
        return hex;
    }

    HCERTSTORE OpenMachineStore(const wchar_t *name)
    {
        return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, name);
    }

    // Adds the certificate to the machine store; added reports whether setup put it there.
    HRESULT TrustCertificate(PCCERT_CONTEXT certificate, const wchar_t *storeName, bool &added)
    {
        added = false;
        HCERTSTORE store = OpenMachineStore(storeName);
        if (store == nullptr)
        {
            return LastErrorHr();
        }
        HRESULT hr = S_OK;
        PCCERT_CONTEXT existing =
            CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, certificate, nullptr);
        if (existing != nullptr)
        {
            CertFreeCertificateContext(existing);
        }
        else if (CertAddCertificateContextToStore(store, certificate, CERT_STORE_ADD_NEW, nullptr))
        {
            added = true;
        }
        else
        {
            hr = LastErrorHr();
        }
        CertCloseStore(store, 0);
        return hr;
    }

    void UntrustCertificate(const std::wstring &thumbprint, const wchar_t *storeName)
    {
        if (thumbprint.size() != 40)
        {
            return;
        }
        BYTE hash[20] = {};
        for (int i = 0; i < 20; ++i)
        {
            hash[i] = static_cast<BYTE>(wcstoul(thumbprint.substr(static_cast<size_t>(i) * 2, 2).c_str(), nullptr, 16));
        }
        CRYPT_HASH_BLOB blob = {sizeof(hash), hash};
        HCERTSTORE store = OpenMachineStore(storeName);
        if (store == nullptr)
        {
            return;
        }
        PCCERT_CONTEXT found = CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH, &blob, nullptr);
        if (found != nullptr)
        {
            // CertDeleteCertificateFromStore frees the context it is given.
            if (CertDeleteCertificateFromStore(found))
            {
                g_log.Write(L"Removed certificate %s from LocalMachine\\%s", thumbprint.c_str(), storeName);
            }
        }
        CertCloseStore(store, 0);
    }

    // --- Registry -----------------------------------------------------------------------------

    class RegKey
    {
    public:
        HRESULT status = S_OK;
        ~RegKey() { Close(); }

        HRESULT Create(HKEY root, const wchar_t *path)
        {
            Close();
            const LSTATUS created = RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_READ | KEY_WRITE | KEY_WOW64_64KEY,
                                                   nullptr, &m_key, nullptr);
            return HRESULT_FROM_WIN32(created);
        }

        bool Open(HKEY root, const wchar_t *path)
        {
            Close();
            return RegOpenKeyExW(root, path, 0, KEY_READ | KEY_WOW64_64KEY, &m_key) == ERROR_SUCCESS;
        }

        void SetString(const wchar_t *name, const std::wstring &value)
        {
            if (FAILED(status)) return;
            status = HRESULT_FROM_WIN32(RegSetValueExW(m_key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))));
        }

        void SetDword(const wchar_t *name, DWORD value)
        {
            if (FAILED(status)) return;
            status = HRESULT_FROM_WIN32(RegSetValueExW(m_key, name, 0, REG_DWORD,
                                                        reinterpret_cast<const BYTE *>(&value), sizeof(value)));
        }

        std::wstring GetString(const wchar_t *name) const
        {
            wchar_t buffer[1024] = {};
            DWORD size = sizeof(buffer) - sizeof(wchar_t);
            DWORD type = 0;
            if (m_key != nullptr &&
                RegQueryValueExW(m_key, name, nullptr, &type, reinterpret_cast<BYTE *>(buffer), &size) == ERROR_SUCCESS &&
                type == REG_SZ)
            {
                return buffer;
            }
            return {};
        }

        DWORD GetDword(const wchar_t *name) const
        {
            DWORD value = 0;
            DWORD size = sizeof(value);
            DWORD type = 0;
            if (m_key != nullptr &&
                RegQueryValueExW(m_key, name, nullptr, &type, reinterpret_cast<BYTE *>(&value), &size) == ERROR_SUCCESS &&
                type == REG_DWORD)
            {
                return value;
            }
            return 0;
        }

    private:
        void Close()
        {
            if (m_key != nullptr)
            {
                RegCloseKey(m_key);
                m_key = nullptr;
            }
        }

        HKEY m_key = nullptr;
    };

    HRESULT ConfigureSettingsProtocol(bool install)
    {
        const std::wstring command = L"\"" + PackageDir() + L"\\" + kSettingsExeName + L"\" \"%1\"";
        RegKey protocol, handler;
        if (protocol.Open(HKEY_LOCAL_MACHINE, kProtocolKey))
        {
            const bool ours = handler.Open(HKEY_LOCAL_MACHINE, kCommandKey) && handler.GetString(nullptr) == command;
            if (!ours) return install ? HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) : S_OK;
            if (!install) return HRESULT_FROM_WIN32(RegDeleteTreeW(HKEY_LOCAL_MACHINE, kProtocolKey));
        }
        else if (!install) return S_OK;

        HRESULT hr = handler.Create(HKEY_LOCAL_MACHINE, kCommandKey);
        if (FAILED(hr)) return hr;
        handler.SetString(nullptr, command);
        if (FAILED(handler.status)) return handler.status;
        hr = protocol.Create(HKEY_LOCAL_MACHINE, kProtocolKey);
        if (FAILED(hr)) return hr;
        protocol.SetString(nullptr, L"URL:Aec3Apo Settings");
        protocol.SetString(L"URL Protocol", L"");
        return protocol.status;
    }

    // --- Audio services --------------------------------------------------------------------------

    bool WaitForServiceState(SC_HANDLE service, DWORD state)
    {
        for (int i = 0; i < 300; ++i)
        {
            SERVICE_STATUS status = {};
            if (!QueryServiceStatus(service, &status))
            {
                return false;
            }
            if (status.dwCurrentState == state)
            {
                return true;
            }
            Sleep(100);
        }
        return false;
    }

    // Restarts the endpoint builder and its dependents (the audio service) so the audio
    // engine picks up the new package and endpoint FX configuration.
    HRESULT RestartAudioServices()
    {
        SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (!manager) return LastErrorHr();
        SC_HANDLE builder = OpenServiceW(manager, L"AudioEndpointBuilder",
            SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS | SERVICE_ENUMERATE_DEPENDENTS);
        if (!builder)
        {
            const HRESULT hr = LastErrorHr();
            CloseServiceHandle(manager);
            return hr;
        }

        HRESULT hr = S_OK;
        std::vector<std::wstring> stopped;
        DWORD needed = 0;
        DWORD count = 0;
        if (!EnumDependentServicesW(builder, SERVICE_ACTIVE, nullptr, 0, &needed, &count))
        {
            if (GetLastError() != ERROR_MORE_DATA) hr = LastErrorHr();
            else
            {
                std::vector<BYTE> buffer(needed);
                auto *entries = reinterpret_cast<LPENUM_SERVICE_STATUSW>(buffer.data());
                if (!EnumDependentServicesW(builder, SERVICE_ACTIVE, entries, needed, &needed, &count))
                    hr = LastErrorHr();
                for (DWORD i = 0; SUCCEEDED(hr) && i < count; ++i)
                {
                    SC_HANDLE dependent = OpenServiceW(manager, entries[i].lpServiceName,
                        SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
                    if (!dependent)
                    {
                        hr = LastErrorHr();
                        break;
                    }
                    SERVICE_STATUS state{};
                    if (!ControlService(dependent, SERVICE_CONTROL_STOP, &state)) hr = LastErrorHr();
                    else
                    {
                        stopped.emplace_back(entries[i].lpServiceName);
                        if (!WaitForServiceState(dependent, SERVICE_STOPPED)) hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                    }
                    CloseServiceHandle(dependent);
                }
            }
        }

        // Even after a timeout, attempt to restore every service we stopped.
        auto start = [](SC_HANDLE service) -> HRESULT {
            if (!StartServiceW(service, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
                return LastErrorHr();
            return WaitForServiceState(service, SERVICE_RUNNING) ? S_OK : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        };
        if (SUCCEEDED(hr))
        {
            SERVICE_STATUS state{};
            if (!ControlService(builder, SERVICE_CONTROL_STOP, &state)) hr = LastErrorHr();
            else
            {
                if (!WaitForServiceState(builder, SERVICE_STOPPED)) hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                const HRESULT started = start(builder);
                if (FAILED(started)) hr = started;
            }
        }
        for (auto it = stopped.rbegin(); it != stopped.rend(); ++it)
        {
            SC_HANDLE dependent = OpenServiceW(manager, it->c_str(), SERVICE_START | SERVICE_QUERY_STATUS);
            const HRESULT started = dependent ? start(dependent) : LastErrorHr();
            if (dependent) CloseServiceHandle(dependent);
            if (FAILED(started)) hr = started;
        }
        g_log.Write(L"Audio service restart: 0x%08lX", hr);
        CloseServiceHandle(builder);
        CloseServiceHandle(manager);
        return hr;
    }

    HRESULT RunOnMtaThread(const std::function<HRESULT()> &work)
    {
        struct Context
        {
            const std::function<HRESULT()> *work;
            HRESULT result;
        } context = {&work, E_FAIL};
        HANDLE thread = CreateThread(
            nullptr, 0,
            [](void *parameter) -> DWORD {
                auto *ctx = static_cast<Context *>(parameter);
                ctx->result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (SUCCEEDED(ctx->result))
                {
                    ctx->result = (*ctx->work)();
                    CoUninitialize();
                }
                return 0;
            },
            &context, 0, nullptr);
        if (thread == nullptr)
        {
            return LastErrorHr();
        }
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        return context.result;
    }

    // --- Install / uninstall ------------------------------------------------------------------------------

    struct Result
    {
        HRESULT hr = S_OK;
        bool rebootRequired = false;
        bool attachmentFailed = false;
        std::wstring details;
    };

    Result Install(const std::wstring &requested)
    {
        Result result;
        const std::wstring installDir = InstallDir();
        const std::wstring packageDir = PackageDir();
        const bool attach = !requested.empty();
        EndpointFx::Endpoint target;
        g_log.Write(L"Installing to %s, direct target '%s'", installDir.c_str(), requested.c_str());

        DWORD build = 0;
        wchar_t number[32]{};
        DWORD size = sizeof(number);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                         L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, number, &size) == ERROR_SUCCESS)
            build = wcstoul(number, nullptr, 10);
        if (build < 26100)
        {
            result.hr = HRESULT_FROM_WIN32(ERROR_OLD_WIN_VERSION);
            result.details = L"This package requires Windows 11 build 26100 or later.";
            return result;
        }
        if (attach)
        {
            result.hr = RunOnMtaThread([&] {
                EndpointFx::Session session;
                HRESULT hr = session.Open();
                if (SUCCEEDED(hr)) hr = session.ResolveEndpoint(requested.c_str(), target);
                if (SUCCEEDED(hr)) hr = session.CheckTarget(target.id.c_str(), EndpointFx::kApoClsid);
                return hr;
            });
            if (FAILED(result.hr))
            {
                result.details = result.hr == E_ABORT ? L"The selected microphone already has a conflicting effect."
                    : L"Cannot verify the selected microphone. No changes were made.";
                return result;
            }
        }

        result.hr = ExtractPayload(packageDir);
        PackageInfo info;
        if (SUCCEEDED(result.hr)) result.hr = ReadPackageInfo(packageDir, info);
        if (FAILED(result.hr))
        {
            result.details = L"The embedded driver package could not be extracted.";
            return result;
        }
        g_log.Write(L"Package %s, APO %s, extension %s", info.componentVersion.c_str(), info.apoClsid.c_str(),
                    info.extensionId.c_str());

        const std::vector<BYTE> bytes = ReadFileBytes(packageDir + L"\\aec3apo_test.cer");
        PCCERT_CONTEXT cert = bytes.empty() ? nullptr :
            CertCreateCertificateContext(X509_ASN_ENCODING, bytes.data(), static_cast<DWORD>(bytes.size()));
        if (!cert)
        {
            result.hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            result.details = L"The embedded test certificate is invalid.";
            return result;
        }

        RegKey previous;
        const bool hadInstall = previous.Open(HKEY_LOCAL_MACHINE, kUninstallKey);
        const std::wstring oldThumbprint = previous.GetString(L"CertThumbprint");
        const bool oldRoot = previous.GetDword(L"CertAddedToRoot") != 0;
        const bool oldPublisher = previous.GetDword(L"CertAddedToTrustedPublisher") != 0;
        const std::wstring thumbprint = Thumbprint(cert);
        const bool sameCert = thumbprint == oldThumbprint;
        bool addedRoot = false;
        bool addedPublisher = false;
        result.hr = TrustCertificate(cert, L"Root", addedRoot);
        if (SUCCEEDED(result.hr)) result.hr = TrustCertificate(cert, L"TrustedPublisher", addedPublisher);
        CertFreeCertificateContext(cert);
        auto undoTrust = [&] {
            if (addedRoot) UntrustCertificate(thumbprint, L"Root");
            if (addedPublisher) UntrustCertificate(thumbprint, L"TrustedPublisher");
        };
        if (FAILED(result.hr))
        {
            undoTrust();
            result.details = L"The test certificate could not be added to the machine trust stores.";
            return result;
        }

        const std::wstring installedSetup = installDir + L"\\" + kSetupExeName;
        const std::wstring self = SelfPath();
        RegKey uninstall;
        result.hr = uninstall.Create(HKEY_LOCAL_MACHINE, kUninstallKey);
        if (SUCCEEDED(result.hr) && _wcsicmp(self.c_str(), installedSetup.c_str()) != 0 &&
            !CopyFileW(self.c_str(), installedSetup.c_str(), FALSE))
            result.hr = LastErrorHr();
        if (FAILED(result.hr))
        {
            undoTrust();
            if (!hadInstall) RegDeleteKeyExW(HKEY_LOCAL_MACHINE, kUninstallKey, KEY_WOW64_64KEY, 0);
            result.details = L"Could not prepare the uninstaller.";
            return result;
        }

        const auto before = FindInstalledInfs();
        bool haveComponent = false;
        bool haveExtension = false;
        for (const InstalledInf &inf : before)
        {
            if (_wcsicmp(inf.originalName.c_str(), kComponentInf) == 0)
                haveComponent |= inf.version == info.componentVersion;
            else
                haveExtension |= inf.version == info.extensionVersion;
        }
        result.hr = RemoveEffectPackDevices(info.extensionId, false, result.rebootRequired);
        if (SUCCEEDED(result.hr)) result.hr = InstallInf(packageDir + L"\\" + kComponentInf, result.rebootRequired);
        if (SUCCEEDED(result.hr)) result.hr = InstallInf(packageDir + L"\\" + kExtensionInf, result.rebootRequired);
        if (FAILED(result.hr))
        {
            // Revert only packages newly staged by this attempt, never an existing version.
            for (const InstalledInf &inf : FindInstalledInfs())
            {
                const bool component = _wcsicmp(inf.originalName.c_str(), kComponentInf) == 0;
                if (component ? !haveComponent && inf.version == info.componentVersion
                              : !haveExtension && inf.version == info.extensionVersion)
                    RemoveInstalledInf(inf, result.rebootRequired);
            }
            undoTrust();
            if (!hadInstall) RegDeleteKeyExW(HKEY_LOCAL_MACHINE, kUninstallKey, KEY_WOW64_64KEY, 0);
            result.details = L"Windows could not install the driver package.";
            return result;
        }

        // Record the installed package before optional attachment. A failed
        // attachment must still leave a repairable, uninstallable installation.
        uninstall.SetString(L"DisplayName", L"Aec3Apo echo cancellation");
        uninstall.SetString(L"DisplayVersion", info.componentVersion);
        uninstall.SetString(L"Publisher", kPublisher);
        uninstall.SetString(L"InstallLocation", installDir);
        uninstall.SetString(L"DisplayIcon", installedSetup);
        uninstall.SetString(L"UninstallString", L"\"" + installedSetup + L"\" /uninstall");
        uninstall.SetString(L"QuietUninstallString", L"\"" + installedSetup + L"\" /uninstall /quiet");
        uninstall.SetDword(L"NoModify", 1);
        uninstall.SetDword(L"NoRepair", 1);
        uninstall.SetDword(L"EstimatedSize", 32 * 1024);
        uninstall.SetString(L"ApoClsid", info.apoClsid);
        uninstall.SetString(L"ExtensionId", info.extensionId);
        uninstall.SetString(L"CertThumbprint", thumbprint);
        uninstall.SetDword(L"CertAddedToRoot", addedRoot || (sameCert && oldRoot));
        uninstall.SetDword(L"CertAddedToTrustedPublisher", addedPublisher || (sameCert && oldPublisher));
        if (FAILED(uninstall.status))
        {
            result.hr = uninstall.status;
            result.details = L"The driver was installed but its uninstall information is incomplete.";
            return result;
        }

        result.hr = ConfigureSettingsProtocol(true);
        if (FAILED(result.hr))
        {
            result.details = L"Driver installed. Could not register the aec3apo settings link.";
            return result;
        }

        const HRESULT configured = RunOnMtaThread([&] {
            EndpointFx::Session session;
            HRESULT hr = session.Open();
            if (FAILED(hr)) return hr;
            // Software component enumeration can lag the extension install.
            for (int i = 0; i < 50; ++i)
            {
                hr = session.CheckPack(info.componentVersion.c_str());
                if (hr == S_OK) break;
                Sleep(100);
            }
            if (hr != S_OK) return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE);
            return attach ? session.SetModeEffect(target.id.c_str(), info.apoClsid.c_str())
                          : session.ClearModeEffectEverywhere(info.apoClsid.c_str());
        });
        g_log.Write(L"Endpoint configuration: 0x%08lX (%s)", configured, target.id.c_str());
        if (FAILED(configured))
        {
            result.hr = configured;
            result.attachmentFailed = attach;
            result.details = L"Driver installed. Could not configure the effect. Check AecEndpointFx status --all.";
            return result;
        }
        uninstall.SetString(L"AttachedEndpoint", target.id);
        if (FAILED(uninstall.status))
        {
            result.hr = uninstall.status;
            result.details = L"Could not record the microphone selection.";
            return result;
        }

        if (configured == S_OK || !haveComponent || !haveExtension)
        {
            result.hr = RestartAudioServices();
            if (FAILED(result.hr))
            {
                result.details = L"Driver installed. Audio services could not be restarted. Restart Windows.";
                return result;
            }
        }

        if (attach)
        {
            result.hr = RunOnMtaThread([&] {
                CComPtr<IMMDeviceEnumerator> enumerator;
                HRESULT hr = enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator));
                if (FAILED(hr)) return hr;
                // The service can be RUNNING while the endpoint graph is still rebuilding.
                for (int attempt = 0; attempt < 20; ++attempt)
                {
                    if (attempt) Sleep(250);
                    CComPtr<IMMDevice> device;
                    hr = enumerator->GetDevice(target.id.c_str(), &device);
                    if (SUCCEEDED(hr))
                    {
                        StreamEffects::Effects effects;
                        hr = StreamEffects::Probe(device, effects, false);
                        if (SUCCEEDED(hr))
                        {
                            if (effects.hasAec && effects.hasNoiseSuppression) return S_OK;
                            hr = HRESULT_FROM_WIN32(ERROR_NOT_READY);
                        }
                    }
                    if (hr == E_ACCESSDENIED) break;
                }
                return hr;
            });
            g_log.Write(L"Communications effects probe: 0x%08lX", result.hr);
            if (FAILED(result.hr))
            {
                result.attachmentFailed = true;
                result.details = L"Driver installed and microphone configured. Windows could not confirm both effects "
                                 L"on the communications stream. Run AecEndpointFx diagnose.";
                return result;
            }
            result.details = L"Attached to " + target.name + L". Windows reports AEC and noise suppression available.";
        }
        else
        {
            result.details = L"Effect Pack registered. Choose Aec3Apo under Settings > System > Sound > "
                             L"(your microphone) > Audio enhancements. If unavailable, reinstall with direct attachment.";
        }

        // Retire old packages only after the new configuration was verified.
        for (const InstalledInf &inf : before)
        {
            const bool component = _wcsicmp(inf.originalName.c_str(), kComponentInf) == 0;
            if (inf.version != (component ? info.componentVersion : info.extensionVersion))
            {
                if (!SetupUninstallOEMInfW(inf.publishedName.c_str(), 0, nullptr))
                    g_log.Write(L"Kept old driver package %s: %lu", inf.publishedName.c_str(), GetLastError());
            }
        }
        // Removing a legacy component INF can delete its global AddReg keys
        // even after they were updated to point at the new DriverStore package.
        if (attach)
        {
            const HRESULT registered = EndpointFx::Registration{}.Install();
            g_log.Write(L"Final direct registration: 0x%08lX", registered);
            if (FAILED(registered))
            {
                result.hr = registered;
                result.attachmentFailed = true;
                result.details = L"Could not restore direct APO registration after upgrade. Retry setup.";
                return result;
            }
        }
        if (!sameCert)
        {
            if (oldRoot) UntrustCertificate(oldThumbprint, L"Root");
            if (oldPublisher) UntrustCertificate(oldThumbprint, L"TrustedPublisher");
        }
        return result;
    }

    Result Uninstall()
    {
        Result result;
        RegKey uninstall;
        const bool registered = uninstall.Open(HKEY_LOCAL_MACHINE, kUninstallKey);
        PackageInfo info;
        info.apoClsid = uninstall.GetString(L"ApoClsid");
        info.extensionId = uninstall.GetString(L"ExtensionId");
        if (info.apoClsid.empty() || info.extensionId.empty())
        {
            // Not installed by this setup (or the record is gone): read the IDs from the payload.
            wchar_t temp[MAX_PATH] = {};
            GetTempPathW(MAX_PATH, temp);
            const std::wstring scratch = std::wstring(temp) + L"Aec3ApoSetupPayload";
            if (SUCCEEDED(ExtractPayload(scratch)))
            {
                ReadPackageInfo(scratch, info);
            }
        }
        g_log.Write(L"Uninstalling (APO %s, extension %s, registered: %d)", info.apoClsid.c_str(), info.extensionId.c_str(),
                    registered);

        if (info.apoClsid.empty() || info.extensionId.empty())
        {
            result.hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            result.details = L"Cannot identify the installed driver.";
            return result;
        }

        result.hr = RunOnMtaThread([&] {
            EndpointFx::Session session;
            HRESULT hr = session.Open();
            return FAILED(hr) ? hr : session.ClearModeEffectEverywhere(info.apoClsid.c_str());
        });
        if (FAILED(result.hr))
        {
            result.details = L"Could not restore microphone settings. Reconnect any missing devices and retry.";
            return result;
        }

        // Extensions first so the component devices they create are not recreated.
        std::vector<InstalledInf> infs = FindInstalledInfs();
        for (PCWSTR name : {kExtensionInf, kComponentInf})
        {
            for (const InstalledInf &inf : infs)
            {
                if (_wcsicmp(inf.originalName.c_str(), name) != 0) continue;
                result.hr = RemoveInstalledInf(inf, result.rebootRequired);
                if (FAILED(result.hr))
                {
                    result.details = L"Could not remove " + inf.publishedName + L". Retry uninstall.";
                    return result;
                }
            }
        }
        result.hr = RemoveEffectPackDevices(info.extensionId, true, result.rebootRequired);
        if (SUCCEEDED(result.hr)) result.hr = RestartAudioServices();
        if (FAILED(result.hr))
        {
            result.details = L"Device cleanup or audio service restart failed. Retry uninstall.";
            return result;
        }

        result.hr = ConfigureSettingsProtocol(false);
        if (FAILED(result.hr))
        {
            result.details = L"Could not remove the aec3apo settings link.";
            return result;
        }

        const std::wstring thumbprint = uninstall.GetString(L"CertThumbprint");
        if (uninstall.GetDword(L"CertAddedToRoot") != 0)
        {
            UntrustCertificate(thumbprint, L"Root");
        }
        if (uninstall.GetDword(L"CertAddedToTrustedPublisher") != 0)
        {
            UntrustCertificate(thumbprint, L"TrustedPublisher");
        }

        if (registered)
        {
            result.hr = HRESULT_FROM_WIN32(RegDeleteKeyExW(HKEY_LOCAL_MACHINE, kUninstallKey, KEY_WOW64_64KEY, 0));
            if (FAILED(result.hr))
            {
                result.details = L"Could not remove the uninstall entry.";
                return result;
            }
        }

        // Remove the install folder. A running setup cannot delete itself, so whatever is
        // still in use is removed at the next restart.
        const std::wstring installDir = InstallDir();
        const std::wstring packageDir = PackageDir();
        for (const PayloadFile &file : kPayload)
        {
            DeleteFileW((packageDir + L"\\" + file.fileName).c_str());
        }
        RemoveDirectoryW(packageDir.c_str());
        const std::wstring installedSetup = installDir + L"\\" + kSetupExeName;
        if (!DeleteFileW(installedSetup.c_str()) && GetFileAttributesW(installedSetup.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            MoveFileExW(installedSetup.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            MoveFileExW(installDir.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        else
        {
            RemoveDirectoryW(installDir.c_str());
        }

        result.details = L"Aec3Apo was removed.";
        return result;
    }

    // --- UI ----------------------------------------------------------------------------------------------------

    // Runs work on a background thread behind a marquee progress dialog. The dialog
    // refuses to close until the work has finished, so it cannot be abandoned mid-way.
    Result RunWithProgress(const wchar_t *instruction, const std::function<Result()> &work)
    {
        struct Context
        {
            const std::function<Result()> *work;
            Result result;
            HWND dialog;
            HANDLE thread;
            volatile LONG done;
        } context = {&work, {}, nullptr, nullptr, 0};

        TASKDIALOGCONFIG config = {};
        config.cbSize = sizeof(config);
        config.dwFlags = TDF_SHOW_MARQUEE_PROGRESS_BAR;
        config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
        config.pszWindowTitle = L"Aec3Apo Setup";
        config.pszMainInstruction = instruction;
        config.pszContent = L"This takes a few seconds. Audio stops briefly while the audio services restart.";
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(&context);
        config.pfCallback = [](HWND hwnd, UINT notification, WPARAM, LPARAM, LONG_PTR data) -> HRESULT {
            auto *ctx = reinterpret_cast<Context *>(data);
            if (notification == TDN_CREATED)
            {
                ctx->dialog = hwnd;
                SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
                SendMessageW(hwnd, TDM_ENABLE_BUTTON, IDCLOSE, FALSE);
                ctx->thread = CreateThread(
                    nullptr, 0,
                    [](void *parameter) -> DWORD {
                        auto *inner = static_cast<Context *>(parameter);
                        inner->result = (*inner->work)();
                        InterlockedExchange(&inner->done, 1);
                        PostMessageW(inner->dialog, TDM_ENABLE_BUTTON, IDCLOSE, TRUE);
                        PostMessageW(inner->dialog, TDM_CLICK_BUTTON, IDCLOSE, 0);
                        return 0;
                    },
                    ctx, 0, nullptr);
                if (ctx->thread == nullptr)
                {
                    ctx->result.hr = LastErrorHr();
                    InterlockedExchange(&ctx->done, 1);
                    PostMessageW(hwnd, TDM_ENABLE_BUTTON, IDCLOSE, TRUE);
                    PostMessageW(hwnd, TDM_CLICK_BUTTON, IDCLOSE, 0);
                }
            }
            else if (notification == TDN_BUTTON_CLICKED)
            {
                return InterlockedCompareExchange(&ctx->done, 0, 0) != 0 ? S_OK : S_FALSE;
            }
            return S_OK;
        };
        const HRESULT shown = TaskDialogIndirect(&config, nullptr, nullptr, nullptr);
        if (FAILED(shown)) context.result.hr = shown;
        if (context.thread != nullptr)
        {
            WaitForSingleObject(context.thread, INFINITE);
            CloseHandle(context.thread);
        }
        return context.result;
    }

    void ShowResult(const wchar_t *action, const Result &result)
    {
        std::wstring content = result.details;
        if (FAILED(result.hr))
        {
            wchar_t code[32] = {};
            swprintf_s(code, L"0x%08lX", static_cast<unsigned long>(result.hr));
            content += L"\n\nError " + std::wstring(code) + L". Details are in " + g_log.Path() + L".";
        }
        else if (result.rebootRequired)
        {
            content += L"\n\nRestart Windows to finish.";
        }
        const std::wstring instruction = std::wstring(action) + (FAILED(result.hr) ? L" failed" : L" complete");
        TaskDialog(nullptr, nullptr, L"Aec3Apo Setup", instruction.c_str(), content.c_str(), TDCBF_CLOSE_BUTTON,
                   FAILED(result.hr) ? TD_ERROR_ICON : TD_INFORMATION_ICON, nullptr);
    }

    bool ConfirmInstall(std::wstring &requested, bool alreadyInstalled)
    {
        std::vector<EndpointFx::Endpoint> endpoints;
        std::vector<std::wstring> labels{L"Use Windows audio enhancements (choose the effect in Settings)"};
        int selected = 100;
        EndpointFx::Session session;
        if (SUCCEEDED(session.Open()) && SUCCEEDED(session.ActiveCaptureEndpoints(endpoints)))
        {
            EndpointFx::Endpoint defaultMic;
            session.ResolveEndpoint(L"default", defaultMic);
            for (const auto &endpoint : endpoints)
            {
                const bool isDefault = endpoint.id == defaultMic.id;
                std::wstring label = L"Attach to " + endpoint.name;
                if (isDefault) label += L" (communications default)";
                std::wstring mfx;
                const HRESULT hr = session.CheckTarget(endpoint.id.c_str(), EndpointFx::kApoClsid);
                if (hr == E_ABORT) label += L" [conflicting effect]";
                else if (FAILED(hr)) label += L" [unavailable]";
                else if (SUCCEEDED(session.ReadModeEffect(endpoint.id.c_str(), mfx)) && !mfx.empty())
                    label += L" [Aec3Apo attached]";
                labels.push_back(label);
                if (requested == endpoint.id || (requested == L"default" && isDefault))
                    selected = 99 + static_cast<int>(labels.size());
            }
        }

        std::vector<TASKDIALOG_BUTTON> choices;
        for (const auto &label : labels)
            choices.push_back({100 + static_cast<int>(choices.size()), label.c_str()});
        TASKDIALOG_BUTTON buttons[] = {{IDOK, alreadyInstalled ? L"Reinstall" : L"Install"}};
        TASKDIALOGCONFIG config{};
        config.cbSize = sizeof(config);
        config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
        config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        config.pszWindowTitle = L"Aec3Apo Setup";
        config.pszMainIcon = TD_SHIELD_ICON;
        config.pszMainInstruction = L"Choose how to enable echo cancellation";
        config.pszContent = L"Direct attachment turns on audio enhancements for the selected microphone. "
                            L"The Windows option removes earlier direct attachments. "
                            L"Setup trusts the test certificate on this PC and may restart audio services.";
        config.cRadioButtons = static_cast<UINT>(choices.size());
        config.pRadioButtons = choices.data();
        config.nDefaultRadioButton = selected;
        config.cButtons = ARRAYSIZE(buttons);
        config.pButtons = buttons;
        config.nDefaultButton = IDOK;
        int button = 0;
        if (FAILED(TaskDialogIndirect(&config, &button, &selected, nullptr)) || button != IDOK) return false;
        requested = selected == 100 ? L"" : endpoints.at(static_cast<size_t>(selected - 101)).id;
        return true;
    }

    bool ConfirmUninstall()
    {
        int button = 0;
        TaskDialog(nullptr, nullptr, L"Aec3Apo Setup", L"Uninstall Aec3Apo echo cancellation?",
                   L"Removes the audio effect, its driver packages, and the test certificate setup added. "
                   L"Audio stops briefly while the audio services restart.",
                   TDCBF_YES_BUTTON | TDCBF_NO_BUTTON, TD_WARNING_ICON, &button);
        return button == IDYES;
    }

    int ExitCodeFor(const Result &result)
    {
        if (result.attachmentFailed) return kExitAttachmentFailed;
        if (FAILED(result.hr))
        {
            return kExitFailed;
        }
        return result.rebootRequired ? kExitRebootRequired : kExitSuccess;
    }
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    bool uninstall = false;
    bool quiet = false;
    std::wstring requested;
    for (int i = 1; i < __argc; ++i)
    {
        const wchar_t *argument = __wargv[i];
        if (_wcsicmp(argument, L"/uninstall") == 0 || _wcsicmp(argument, L"-uninstall") == 0)
        {
            uninstall = true;
        }
        else if (_wcsicmp(argument, L"/quiet") == 0 || _wcsicmp(argument, L"/q") == 0 || _wcsicmp(argument, L"-quiet") == 0)
        {
            quiet = true;
        }
        else if (_wcsicmp(argument, L"/attach") == 0 || _wcsicmp(argument, L"-attach") == 0)
        {
            requested = L"default";
        }
        else if (_wcsicmp(argument, L"/endpoint") == 0 && i + 1 < __argc)
        {
            requested = __wargv[++i];
            if (requested.empty()) return ERROR_INVALID_PARAMETER;
        }
        else
        {
            return ERROR_INVALID_PARAMETER;
        }
    }

    g_log.Open();
    g_log.Write(L"==== Aec3ApoSetup %s%s%s ====", uninstall ? L"/uninstall" : L"install", quiet ? L" /quiet" : L"",
                requested.empty() ? L"" : L" /attach");

    INITCOMMONCONTROLSEX controls = {sizeof(controls), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&controls);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Result result;
    if (uninstall)
    {
        if (!quiet && !ConfirmUninstall())
        {
            g_log.Write(L"Uninstall cancelled");
            return kExitCancelled;
        }
        result = quiet ? Uninstall() : RunWithProgress(L"Uninstalling Aec3Apo...", Uninstall);
        if (!quiet)
        {
            ShowResult(L"Uninstall", result);
        }
    }
    else
    {
        RegKey existing;
        const bool alreadyInstalled = existing.Open(HKEY_LOCAL_MACHINE, kUninstallKey);
        if (!quiet && requested.empty()) requested = existing.GetString(L"AttachedEndpoint");
        if (!quiet && !ConfirmInstall(requested, alreadyInstalled))
        {
            g_log.Write(L"Install cancelled");
            return kExitCancelled;
        }
        result = quiet ? Install(requested) : RunWithProgress(L"Installing Aec3Apo...", [&] { return Install(requested); });
        if (!quiet)
        {
            ShowResult(L"Installation", result);
        }
    }

    g_log.Write(L"Finished: hr=0x%08lX reboot=%d", static_cast<unsigned long>(result.hr), result.rebootRequired);
    CoUninitialize();
    return ExitCodeFor(result);
}
