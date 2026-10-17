//
// AecEndpointFx.cpp
//
// Command line front end for EndpointFx.h: attaches the Aec3Apo MFX to a capture
// endpoint, or detaches it.
//
// Usage:
//   AecEndpointFx list
//   AecEndpointFx set   <endpoint-id|default> <apo-clsid>
//   AecEndpointFx clear <endpoint-id|default|all> <apo-clsid>
//
// "default" selects the default communications capture endpoint; "all" clears the
// APO from every active capture endpoint that uses it.
//

#include "EndpointFx.h"

#include <cstdio>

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
        EndpointFx::Session session;
        hr = session.Open();

        if (SUCCEEDED(hr) && command == L"list")
        {
            std::vector<EndpointFx::Endpoint> endpoints;
            hr = session.ActiveCaptureEndpoints(endpoints);
            for (const EndpointFx::Endpoint &endpoint : endpoints)
            {
                const std::wstring mfx = session.ReadModeEffect(endpoint.id.c_str());
                wprintf(L"%s\n  id:  %s\n  mfx: %s\n", endpoint.name.c_str(), endpoint.id.c_str(),
                        mfx.empty() ? L"(none)" : mfx.c_str());
            }
        }
        else if (SUCCEEDED(hr) && command == L"clear" && _wcsicmp(argv[2], L"all") == 0)
        {
            std::vector<EndpointFx::Endpoint> cleared;
            hr = session.ClearModeEffectEverywhere(argv[3], &cleared);
            for (const EndpointFx::Endpoint &endpoint : cleared)
            {
                wprintf(L"Cleared: %s (%s)\n", endpoint.name.c_str(), endpoint.id.c_str());
            }
        }
        else if (SUCCEEDED(hr))
        {
            EndpointFx::Endpoint endpoint;
            hr = session.ResolveEndpoint(argv[2], endpoint);
            if (SUCCEEDED(hr))
            {
                wprintf(L"Endpoint: %s (%s)\n", endpoint.name.c_str(), endpoint.id.c_str());
                hr = (command == L"set") ? session.SetModeEffect(endpoint.id.c_str(), argv[3])
                                         : session.ClearModeEffect(endpoint.id.c_str(), argv[3]);
                if (hr == E_ABORT)
                {
                    fwprintf(stderr, L"Endpoint already has mode effect %s; refusing to replace it.\n",
                             session.ReadModeEffect(endpoint.id.c_str()).c_str());
                }
            }
            if (SUCCEEDED(hr))
            {
                wprintf(L"%s: mode effect is now %s\n", command.c_str(),
                        session.ReadModeEffect(endpoint.id.c_str()).c_str());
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
