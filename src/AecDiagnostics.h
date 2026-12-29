#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <sddl.h>
#include <atomic>
#include <new>
#include "AecSettings.h"

struct NoiseReading
{
    uint8_t speechPercent{}, mixPercent{}, reductionDb{}, adaptive{};
};
static_assert(std::atomic<NoiseReading>::is_always_lock_free);

// One page per capture endpoint and mode. Never share audio data or take
// configuration from the mapping. Unavailable diagnostics must not stop audio.
struct AecCounters
{
    std::atomic<UINT64> captureFrames{}, matched{}, missing{}, outOfWindow{}, underruns{};
    std::atomic<UINT64> callbacks{}, totalTicks{}, worstTicks{};
    std::atomic<UINT64> acceptCalls{}, renderFrames{}, overflows{}, discontinuities{};
    int captureRate{}, renderRate{};
    bool hasReference{};
    wchar_t renderId[256]{};
    std::atomic<bool> ready{};
    AecSettings::AtomicValues applied;
    std::atomic<NoiseReading> noise{};
};
static_assert(std::atomic<UINT64>::is_always_lock_free);
static_assert(std::atomic<AecCounters *>::is_always_lock_free);

inline void AecMappingName(PCWSTR endpoint, REFGUID mode, wchar_t (&name)[384])
{
    wchar_t guid[40]{};
    StringFromGUID2(mode, guid, ARRAYSIZE(guid));
    swprintf_s(name, L"Global\\Aec3Apo.v5.%s.%s", endpoint, guid);
}

class AecCallbackTimer
{
public:
    explicit AecCallbackTimer(AecCounters *stats) : m_stats(stats)
    {
        if (m_stats) QueryPerformanceCounter(&m_start);
    }

    ~AecCallbackTimer()
    {
        if (!m_stats) return;
        LARGE_INTEGER end;
        QueryPerformanceCounter(&end);
        const UINT64 elapsed = end.QuadPart - m_start.QuadPart;
        // Only the capture thread writes these counters.
        m_stats->totalTicks.fetch_add(elapsed, std::memory_order_relaxed);
        if (elapsed > m_stats->worstTicks.load(std::memory_order_relaxed))
        {
            m_stats->worstTicks.store(elapsed, std::memory_order_relaxed);
        }
        m_stats->callbacks.fetch_add(1, std::memory_order_relaxed);
    }

private:
    LARGE_INTEGER m_start{};
    AecCounters *m_stats;
};

class AecDiagnostics
{
    std::atomic<AecCounters *> m_active{};
    AecCounters *m_view = nullptr;
    HANDLE m_mapping = nullptr;
    wchar_t m_endpoint[256]{};
    wchar_t m_render[256]{};

    static void GetId(IMMDevice *device, wchar_t (&id)[256])
    {
        LPWSTR value = nullptr;
        id[0] = 0;
        if (device && SUCCEEDED(device->GetId(&value)))
        {
            if (wcslen(value) < ARRAYSIZE(id))
            {
                wcscpy_s(id, value);
            }
            CoTaskMemFree(value);
        }
    }

public:
    AecCounters *Active() const { return m_active.load(std::memory_order_acquire); }
    ~AecDiagnostics() { Stop(); }
    void SetEndpoint(IMMDevice *device) { GetId(device, m_endpoint); }
    void SetRender(IMMDevice *device) { GetId(device, m_render); }

    // Control thread only. A callback can still hold the previous pointer after
    // disabling diagnostics, so release the view only after UnlockForProcess.
    void Enable(bool enabled, REFGUID mode, int captureRate, int renderRate, bool hasReference)
    {
        if (enabled && !m_view) Create(mode, captureRate, renderRate, hasReference);
        if (m_view) m_view->ready.store(enabled, std::memory_order_release);
        m_active.store(enabled ? m_view : nullptr, std::memory_order_release);
    }

    void Stop()
    {
        m_active.store(nullptr, std::memory_order_release);
        if (m_view)
        {
            m_view->ready.store(false, std::memory_order_release);
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_mapping)
        {
            CloseHandle(m_mapping);
            m_mapping = nullptr;
        }
    }

private:
    void Create(REFGUID mode, int captureRate, int renderRate, bool hasReference)
    {
        if (!m_endpoint[0]) return;

        wchar_t name[384];
        AecMappingName(m_endpoint, mode, name);
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GR;;;IU)", SDDL_REVISION_1, &descriptor, nullptr))
        {
            return;
        }
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
        m_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0,
                                       sizeof(AecCounters), name);
        const DWORD error = GetLastError();
        LocalFree(descriptor);
        if (!m_mapping) return;

        // Never write to an object pre-created by another process or another APO instance.
        void *view = error == ERROR_ALREADY_EXISTS ? nullptr :
            MapViewOfFile(m_mapping, FILE_MAP_WRITE, 0, 0, sizeof(AecCounters));
        if (!view)
        {
            Stop();
            return;
        }
        m_view = new (view) AecCounters{};
        m_view->captureRate = captureRate;
        m_view->renderRate = renderRate;
        m_view->hasReference = hasReference;
        if (hasReference) wcscpy_s(m_view->renderId, m_render);
    }
};
