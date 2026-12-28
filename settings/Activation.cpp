#include "Activation.h"

#include <appmodel.h>
#include <atlbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shldisp.h>
#include <exdisp.h>
#include <format>

int __stdcall wXamlGeneratedMain();

namespace
{
    constexpr wchar_t route[] = L"aec3apo://NavigateToEndpoint";

    HRESULT ReadActivationUri(std::wstring &uri, bool allowForwarded)
    {
        int argc = 0;
        auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!argv) return HRESULT_FROM_WIN32(GetLastError());
        const bool forwarded = argc == 3 && wcscmp(argv[2], L"--desktop") == 0;
        if (argc == 2 || (allowForwarded && forwarded)) uri = argv[1];
        LocalFree(argv);

        if (_wcsnicmp(uri.c_str(), route, ARRAYSIZE(route) - 1) != 0 ||
            uri.find_first_of(L"\"\r\n") != std::wstring::npos)
            return E_INVALIDARG;
        return S_OK;
    }

    // More settings can launch the protocol handler with Settings' package
    // identity. The shared WinUI runtime needs an unpackaged desktop process.
    HRESULT OpenFromDesktop()
    {
        // Never forward the same request twice.
        std::wstring uri;
        HRESULT hr = ReadActivationUri(uri, false);
        if (FAILED(hr)) return hr;

        wchar_t exe[MAX_PATH];
        const DWORD length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
        if (!length || length >= ARRAYSIZE(exe)) return HRESULT_FROM_WIN32(GetLastError());

        CComPtr<IShellWindows> windows;
        hr = windows.CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER);
        if (FAILED(hr)) return hr;
        CComVariant desktop(CSIDL_DESKTOP), empty;
        CComPtr<IDispatch> dispatch;
        long window = 0;
        hr = windows->FindWindowSW(&desktop, &empty, SWC_DESKTOP, &window, SWFO_NEEDDISPATCH, &dispatch);
        if (FAILED(hr)) return hr;
        if (!dispatch) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

        CComPtr<IShellBrowser> browser;
        hr = IUnknown_QueryService(dispatch, SID_STopLevelBrowser, IID_PPV_ARGS(&browser));
        if (FAILED(hr)) return hr;
        CComPtr<IShellView> view;
        hr = browser->QueryActiveShellView(&view);
        if (FAILED(hr)) return hr;
        CComPtr<IDispatch> background;
        hr = view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background));
        if (FAILED(hr)) return hr;
        CComQIPtr<IShellFolderViewDual> folder(background);
        if (!folder) return E_NOINTERFACE;
        CComPtr<IDispatch> application;
        hr = folder->get_Application(&application);
        if (FAILED(hr)) return hr;
        CComQIPtr<IShellDispatch2> shell(application);
        if (!shell) return E_NOINTERFACE;
        CComVariant arguments((L"\"" + uri + L"\" --desktop").c_str());
        return shell->ShellExecute(CComBSTR(exe), arguments, empty, empty, CComVariant(SW_SHOWNORMAL));
    }
}

HRESULT GetActivatedEndpointId(std::wstring &id)
{
    std::wstring uri;
    HRESULT hr = ReadActivationUri(uri, true);
    if (FAILED(hr)) return hr;

    const wchar_t *query = uri.c_str() + ARRAYSIZE(route) - 1;
    if (*query == L'/') ++query;
    constexpr wchar_t parameter[] = L"?EndpointId=";
    if (_wcsnicmp(query, parameter, ARRAYSIZE(parameter) - 1) != 0) return E_INVALIDARG;

    std::wstring path = query + ARRAYSIZE(parameter) - 1;
    hr = UrlUnescapeW(path.data(), nullptr, nullptr, URL_UNESCAPE_INPLACE);
    if (FAILED(hr)) return hr;
    path.resize(wcslen(path.c_str()));

    // Windows Settings wraps the MMDevice ID in a capture device interface path.
    constexpr wchar_t prefix[] = L"\\\\?\\SWD#MMDEVAPI#";
    constexpr wchar_t suffix[] = L"#{2eef81be-33fa-4800-9670-1cd474972c3f}";
    constexpr size_t overhead = ARRAYSIZE(prefix) + ARRAYSIZE(suffix) - 2;
    if (path.size() <= overhead || _wcsnicmp(path.c_str(), prefix, ARRAYSIZE(prefix) - 1) != 0 ||
        _wcsicmp(path.c_str() + path.size() - (ARRAYSIZE(suffix) - 1), suffix) != 0)
        return E_INVALIDARG;
    id = path.substr(ARRAYSIZE(prefix) - 1, path.size() - overhead);
    return S_OK;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    UINT32 length = 0;
    const LONG status = GetCurrentPackageFullName(&length, nullptr);
    if (status == APPMODEL_ERROR_NO_PACKAGE) return wXamlGeneratedMain();

    HRESULT hr = HRESULT_FROM_WIN32(status);
    if (status == ERROR_INSUFFICIENT_BUFFER)
    {
        hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (SUCCEEDED(hr))
        {
            hr = OpenFromDesktop();
            CoUninitialize();
        }
    }
    if (SUCCEEDED(hr)) return 0;
    const auto message = std::format(L"Could not start the desktop settings app (0x{:08X}).", ULONG(hr));
    MessageBoxW(nullptr, message.c_str(), L"Aec3Apo Settings", MB_OK | MB_ICONERROR);
    return 1;
}
