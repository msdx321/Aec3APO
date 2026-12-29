//
// AecApo.h -- Copyright (c) Microsoft Corporation. All rights reserved.
//
// Description:
//
//   Declaration of the CAecApoMFX class.
//

#pragma once

#include <audioenginebaseapo.h>
#include <BaseAudioProcessingObject.h>
#include "AecApoDll_h.h"

#include <commonmacros.h>

#include <audioengineextensionapo.h>
#include <vector>
#include <cstdint>
#include <atomic>

#include "Aec3.h"
#include "AecDiagnostics.h"
#include "AecSettings.h"
#include "SampleFifo.h"
#include "VoiceEnhancer.h"
#include <memory>

_Analysis_mode_(_Analysis_code_type_user_driver_)

    enum class AecSampleFormat {
        kUnknown = 0,
        kFloat32,
        kPcm16,
        kPcm24Packed,
        kPcm24In32,
        kPcm32
    };

typedef struct SpeexResamplerState_ SpeexResamplerState;
typedef struct DenoiseState DenoiseState;

// Forward declare Speex and RNNoise destroy functions
extern "C" void speex_resampler_destroy(SpeexResamplerState *st);
extern "C" void rnnoise_destroy(DenoiseState *st);

// RAII wrappers for Speex and RNNoise resources using unique_ptr with custom deleters
namespace ResourceRAII
{
    template <typename T, void (*Destroy)(T *)>
    struct Destroyer
    {
        void operator()(T *state) const noexcept
        {
            if (state != nullptr)
            {
                Destroy(state);
            }
        }
    };
}

namespace SpeexResamplerRAII
{
    using ResamplerStatePtr = std::unique_ptr<
        SpeexResamplerState,
        ResourceRAII::Destroyer<SpeexResamplerState, speex_resampler_destroy>>;
}

namespace RnnoiseRAII
{
    using DenoiseStatePtr = std::unique_ptr<
        DenoiseState,
        ResourceRAII::Destroyer<DenoiseState, rnnoise_destroy>>;
}

#pragma AVRT_VTABLES_BEGIN
// Aec APO class - MFX
class CAecApoMFX : public CComObjectRootEx<CComMultiThreadModel>,
                   public CComCoClass<CAecApoMFX, &CLSID_AecApoMFX>,
                   public CBaseAudioProcessingObject,
                   public IAudioSystemEffects3,
                   public IAudioProcessingObjectNotifications,
                   public IApoAcousticEchoCancellation,
                   public IApoAuxiliaryInputConfiguration,
                   public IApoAuxiliaryInputRT
{
public:
    CAecApoMFX()
        : CBaseAudioProcessingObject(sm_RegProperties)
    {
    }
    ~CAecApoMFX() = default;

    DECLARE_REGISTRY_RESOURCEID(IDR_AECAPOMFX)

    BEGIN_COM_MAP(CAecApoMFX)
    COM_INTERFACE_ENTRY(IAudioSystemEffects)
    COM_INTERFACE_ENTRY(IAudioSystemEffects2)
    COM_INTERFACE_ENTRY(IAudioSystemEffects3)
    COM_INTERFACE_ENTRY(IAudioProcessingObjectNotifications)
    COM_INTERFACE_ENTRY(IAudioProcessingObjectRT)
    COM_INTERFACE_ENTRY(IAudioProcessingObject)
    COM_INTERFACE_ENTRY(IAudioProcessingObjectConfiguration)
    COM_INTERFACE_ENTRY(IApoAcousticEchoCancellation)
    COM_INTERFACE_ENTRY(IApoAuxiliaryInputConfiguration)
    COM_INTERFACE_ENTRY(IApoAuxiliaryInputRT)
    END_COM_MAP()

    DECLARE_PROTECT_FINAL_CONSTRUCT()

public:
    STDMETHOD_(void, APOProcess)(UINT32 u32NumInputConnections,
                                 APO_CONNECTION_PROPERTY **ppInputConnections, UINT32 u32NumOutputConnections,
                                 APO_CONNECTION_PROPERTY **ppOutputConnections);

    STDMETHOD(GetLatency)(HNSTIME *pTime);

    STDMETHOD(LockForProcess)(UINT32 u32NumInputConnections,
                              APO_CONNECTION_DESCRIPTOR **ppInputConnections,
                              UINT32 u32NumOutputConnections, APO_CONNECTION_DESCRIPTOR **ppOutputConnections);

    STDMETHOD(UnlockForProcess)() override;
    STDMETHOD(Initialize)(UINT32 cbDataSize, BYTE *pbyData);

    // IAudioSystemEffects2
    STDMETHOD(GetEffectsList)(_Outptr_result_buffer_maybenull_(*pcEffects) LPGUID *ppEffectsIds, _Out_ UINT *pcEffects, _In_ HANDLE Event);

    // IAudioProcessingObject
    STDMETHOD(IsInputFormatSupported)(IAudioMediaType *pOutputFormat, IAudioMediaType *pRequestedInputFormat, IAudioMediaType **ppSupportedInputFormat);
    STDMETHOD(IsOutputFormatSupported)(IAudioMediaType *pInputFormat, IAudioMediaType *pRequestedOutputFormat, IAudioMediaType **ppSupportedOutputFormat);

    // IAPOAuxiliaryInputConfiguration
    STDMETHOD(AddAuxiliaryInput)(
        DWORD dwInputId,
        UINT32 cbDataSize,
        BYTE *pbyData,
        APO_CONNECTION_DESCRIPTOR *pInputConnection) override;
    STDMETHOD(RemoveAuxiliaryInput)(
        DWORD dwInputId) override;
    STDMETHOD(IsInputFormatSupported)(
        IAudioMediaType *pRequestedInputFormat,
        IAudioMediaType **ppSupportedInputFormat) override;

    // IAPOAuxiliaryInputRT
    STDMETHOD_(void, AcceptInput)(
        DWORD dwInputId,
        const APO_CONNECTION_PROPERTY *pInputConnection) override;

    // IAudioSystemEffects3
    STDMETHOD(GetControllableSystemEffectsList)(
        _Outptr_result_buffer_maybenull_(*numEffects) AUDIO_SYSTEMEFFECT **effects, _Out_ UINT *numEffects, _In_opt_ HANDLE event) override;

    STDMETHODIMP SetAudioSystemEffectState(GUID, AUDIO_SYSTEMEFFECT_STATE) override { return E_NOTIMPL; }

    // IAudioProcessingObjectNotifications
    STDMETHOD(GetApoNotificationRegistrationInfo)(_Out_writes_(*count) APO_NOTIFICATION_DESCRIPTOR **apoNotifications, _Out_ DWORD *count) override;
    STDMETHOD_(void, HandleNotification)(_In_ APO_NOTIFICATION *apoNotification) override;

public:
    DWORD m_auxiliaryInputId = 0;
    bool m_hasAuxiliaryInput = false;
    static const CRegAPOProperties<1> sm_RegProperties; // registration properties
    GUID m_audioSignalProcessingMode = GUID_NULL;
    UINT32 m_inputSamplesPerFrame = 0;
    UINT32 m_renderSamplesPerFrame = 0;
    int m_renderSampleRateHz = 0;
    int m_sampleRateHz = 0;
    size_t m_frameSize = 0;
    AecSampleFormat m_inputSampleFormat = AecSampleFormat::kUnknown;
    AecSampleFormat m_outputSampleFormat = AecSampleFormat::kUnknown;
    AecSampleFormat m_renderSampleFormat = AecSampleFormat::kUnknown;

private:
    enum class ReferenceLookupStatus
    {
        kMatched,
        kNoReference,
        kOutOfWindow
    };

    // Helper methods for LockForProcess
    HRESULT ValidateAndSetupFormats(
        APO_CONNECTION_DESCRIPTOR **ppInputConnections,
        APO_CONNECTION_DESCRIPTOR **ppOutputConnections);
    void InitializeProcessingBuffers(UINT32 maxCaptureFrames);
    void InitializeRenderReferenceProcessors();
    void InitializeRnnoiseProcessors();
    void ResetRenderReferenceState();
    UINT64 SamplesToQpcTicks(size_t sampleCount, int sampleRateHz) const;
    void QueueCaptureSamples(const float *samples, size_t sampleCount, UINT64 firstSampleQpc);
    void ProcessCaptureFrame(const float *frameData, UINT64 captureFrameQpc);
    void QueueRenderReferenceSamples(const float *samples, size_t sampleCount, UINT64 firstSampleQpc);
    void PublishRenderReferenceFrame(const float *frameData, UINT64 frameStartQpc);
    ReferenceLookupStatus TryGetRenderReferenceFrame(UINT64 captureQpc,
                                                     float *outFrame,
                                                     size_t frameSize);

    // Helper method for APOProcess
    bool HasRealtimeScratchCapacity(UINT32 frames) const;
    void WriteSilentOutput(APO_CONNECTION_PROPERTY *outputConnection, void *outputBuffer, UINT32 frames) const;
    APO_BUFFER_FLAGS WriteProcessedOutput(void *outputBuffer,
                                          UINT32 frames,
                                          UINT64 inputQpc);
    void CancelEcho(UINT64 captureQpc);
    bool PrepareRnnoiseInput(std::vector<float> &captureFrameScratch);
    void CopyRnnoiseOutputToCapture(std::vector<float> &captureFrameScratch);
    float ProcessRnnoiseFrame(std::vector<float> &captureFrameScratch);
    float MixNoise(const AecSettings::Values &settings, float speechProbability);

    struct EffectMix
    {
        void Initialize(size_t latency, size_t frameSize, int percent);
        void SaveInput(const std::vector<float> &frame);
        void Blend(std::vector<float> &frame, int percent);

        std::vector<float> history;
        size_t cursor = 0;
        int previous = 100;
    };

    CComPtr<IMMDevice> m_captureDevice;
    AecSettings::Values m_defaults;
    AecSettings::AtomicValues m_settings;
    CComAutoCriticalSection m_effectsLock;
    CHandle m_effectsEvent;
    CHandle m_controllableEvent;
    EffectMix m_echoMix;
    EffectMix m_noiseMix;
    bool m_speechActive = false;
    int m_quietFrames = 0;
    float m_pauseGain = 1.0f;
    AecDiagnostics m_stats;
    bool m_processing = false; // Guarded by m_effectsLock together with the diagnostics mapping.
    SampleFifo m_outputFifo;
    UINT32 m_maxRenderFrames = 0;
    HNSTIME m_latency = 0;
    std::vector<float> m_renderScratch;
    std::vector<float> m_renderResampledScratch;
    std::vector<float> m_renderAssemblyScratch;
    std::vector<float> m_captureAssemblyScratch;
    std::vector<float> m_renderFrameScratch;
    std::vector<float> m_captureScratch;
    std::vector<float> m_captureFrameScratch;
    std::vector<float> m_outputScratch;
    Aec3 m_aec3;
    SpeexResamplerRAII::ResamplerStatePtr m_renderResampler;
    UINT64 m_renderResamplerLatencyQpc = 0;

    RnnoiseRAII::DenoiseStatePtr m_rnnoiseState;
    SpeexResamplerRAII::ResamplerStatePtr m_rnnoiseResamplerIn;
    SpeexResamplerRAII::ResamplerStatePtr m_rnnoiseResamplerOut;
    int m_rnnoiseFrameSize = 0;
    std::vector<float> m_rnnoiseInputScratch;
    std::vector<float> m_rnnoiseOutputScratch;
    VoiceEnhancer m_voiceEnhancer;

    std::vector<float> m_renderReferenceRing;
    std::vector<UINT64> m_renderReferenceQpc;
    // AcceptInput owns the write cursor, APOProcess owns the read cursor.
    // The producer can invalidate a discontinuous prefix but never overwrite an unread slot.
    std::atomic<uint64_t> m_renderReferenceReadCounter{0};
    std::atomic<uint64_t> m_renderReferenceValidFrom{0};
    std::atomic<uint64_t> m_renderReferenceWriteCounter{0};
    size_t m_renderReferenceSlotCount = 0;
    size_t m_renderAssemblyCount = 0;
    size_t m_captureAssemblyCount = 0;
    UINT64 m_nextRenderQpc = 0;
    UINT64 m_renderAssemblyStartQpc = 0;
    UINT64 m_captureAssemblyStartQpc = 0;
    UINT64 m_qpcTicksPerSecond = 0;
};
#pragma AVRT_VTABLES_END

OBJECT_ENTRY_AUTO(__uuidof(AecApoMFX), CAecApoMFX)
