#include "EndpointFx.h"
#include "StreamEffects.h"

namespace
{
    using EndpointFx::kApoClsid;

    HRESULT Describe(EndpointFx::Session &session, const EndpointFx::Endpoint &endpoint, bool diagnose)
    {
        wprintf(L"%s\n  id: %s\n", endpoint.name.c_str(), endpoint.id.c_str());
        std::wstring mfx;
        HRESULT hr = session.ReadModeEffect(endpoint.id.c_str(), mfx);
        if (FAILED(hr)) wprintf(L"  MFX unavailable (0x%08lX)\n", static_cast<DWORD>(hr));
        else wprintf(L"  MFX: %s\n", mfx.empty() ? L"(none)" : mfx.c_str());

        std::vector<std::wstring> composite;
        const HRESULT chain = session.ReadComposite(endpoint.id.c_str(), composite);
        if (FAILED(chain)) wprintf(L"  Composite MFX unavailable (0x%08lX)\n", static_cast<DWORD>(chain));
        for (const auto &id : composite) wprintf(L"  Composite MFX: %s\n", id.c_str());

        EndpointFx::Property disabled;
        const HRESULT sysfx = session.ReadDisabled(endpoint.id.c_str(), disabled);
        if (FAILED(sysfx)) wprintf(L"  Audio enhancements unavailable (0x%08lX)\n", static_cast<DWORD>(sysfx));
        else wprintf(L"  Audio enhancements: %s\n", disabled.vt == VT_EMPTY ? L"default" :
                     disabled.ulVal == ENDPOINT_SYSFX_DISABLED ? L"off" : L"on");

        const HRESULT target = session.CheckTarget(endpoint.id.c_str(), kApoClsid);
        if (target == E_ABORT) wprintf(L"  Direct attachment blocked by another effect.\n");
        else if (FAILED(target)) wprintf(L"  Cannot verify direct attachment (0x%08lX).\n", static_cast<DWORD>(target));
        else wprintf(L"  Direct attachment: %s\n", _wcsicmp(mfx.c_str(), kApoClsid) == 0 ? L"configured" : L"available");

        if (!diagnose)
        {
            StreamEffects::PrintCounters(endpoint.id.c_str());
            return FAILED(hr) ? hr : chain;
        }
        CComPtr<IMMDeviceEnumerator> enumerator;
        hr = enumerator.CoCreateInstance(__uuidof(MMDeviceEnumerator));
        if (FAILED(hr)) return hr;
        CComPtr<IMMDevice> device;
        hr = enumerator->GetDevice(endpoint.id.c_str(), &device);
        if (FAILED(hr)) return hr;
        StreamEffects::Effects effects;
        return StreamEffects::Probe(device, effects, true);
    }

    HRESULT Run(const std::wstring &command, int argc, wchar_t **argv)
    {
        EndpointFx::Session session;
        HRESULT hr = session.Open();
        if (FAILED(hr)) return hr;
        if (command == L"set" || command == L"clear")
        {
            if (command == L"clear" && _wcsicmp(argv[2], L"all") == 0)
                return session.ClearModeEffectEverywhere(argv[3]);

            EndpointFx::Endpoint endpoint;
            hr = session.ResolveEndpoint(argv[2], endpoint);
            if (FAILED(hr)) return hr;
            wprintf(L"%s: %s (%s)\n", command.c_str(), endpoint.name.c_str(), endpoint.id.c_str());
            hr = command == L"set" ? session.SetModeEffect(endpoint.id.c_str(), argv[3])
                                   : session.ClearModeEffect(endpoint.id.c_str(), argv[3]);
            if (hr == E_ABORT) fwprintf(stderr, L"Conflicting effect or changed endpoint settings. No overwrite.\n");
            return hr;
        }

        const HRESULT pack = session.CheckPack();
        wprintf(L"Effect Pack registration: %s (0x%08lX)\n",
                pack == S_OK ? L"present" : pack == S_FALSE ? L"absent" : L"unknown", static_cast<DWORD>(pack));
        wchar_t server[1024]{};
        DWORD size = sizeof(server);
        const std::wstring key = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + kApoClsid + L"\\InprocServer32";
        const LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, RRF_RT_REG_SZ,
                                            nullptr, server, &size);
        wprintf(L"Direct COM: %s\n", status == ERROR_SUCCESS ? server :
                status == ERROR_FILE_NOT_FOUND ? L"(none)" : L"(unavailable)");

        const bool all = command == L"list" || (argc == 3 && wcscmp(argv[2], L"--all") == 0);
        std::vector<EndpointFx::Endpoint> endpoints;
        EndpointFx::Endpoint defaultMic;
        if (SUCCEEDED(session.ResolveEndpoint(L"default", defaultMic)))
            wprintf(L"Default communications microphone: %s\n", defaultMic.name.c_str());
        if (all) hr = session.ActiveCaptureEndpoints(endpoints);
        else hr = session.ResolveEndpoint(argc == 3 ? argv[2] : L"default", endpoints.emplace_back());
        if (FAILED(hr)) return hr;
        for (const auto &endpoint : endpoints)
        {
            const HRESULT result = Describe(session, endpoint, command == L"diagnose");
            if (FAILED(result)) hr = result;
        }
        return hr;
    }
}

int wmain(int argc, wchar_t **argv)
{
    const std::wstring command = argc >= 2 ? argv[1] : L"";
    if (!((command == L"list" && argc == 2) ||
          ((command == L"status" || command == L"diagnose") && argc <= 3) ||
          ((command == L"set" || command == L"clear") && argc == 4 && _wcsicmp(argv[3], kApoClsid) == 0)))
    {
        fwprintf(stderr, L"usage: AecEndpointFx list | status [--all|id] | diagnose [--all|id] | "
                         L"set <id|default> <apo-clsid> | clear <id|default|all> <apo-clsid>\n");
        return 2;
    }

    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init)) return 1;
    const HRESULT hr = Run(command, argc, argv);
    CoUninitialize();
    if (FAILED(hr))
        fwprintf(stderr, L"%s failed: 0x%08lX\n", command.c_str(), static_cast<DWORD>(hr));
    return SUCCEEDED(hr) ? 0 : 1;
}
