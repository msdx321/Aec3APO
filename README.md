# Aec3Apo

I kicked off this project because I wanted hands-free gaming and chat without living in my earphones.

Aec3Apo is a Windows Audio Processing Object (APO) for capture endpoints (microphones). It applies acoustic echo cancellation using SpeexDSP, noise suppression using RNNoise, and low-latency voice enhancement. Processed output is mono. RAW capture preserves the original channels and samples.

## Build requirements

- Windows 11 x64 build 26100 or later for installation.
- Visual Studio 2026 (v18) with Desktop development with C++.
- Windows Driver Kit 28000. The NuGet package target is `Microsoft.Windows.WDK.x64` `10.0.28000.1839`; an installed SDK/WDK `10.0.28000.0` is used as the local fallback.
- CMake 3.20+ (for SpeexDSP and RNNoise helper builds)

Submodules
- `git submodule update --init --recursive`

RNNoise model
- `rnnoise_model\\rnnoise_data.c` and `rnnoise_model\\rnnoise_data.h` must exist (built into rnnoise.lib).

Build (x64)
- Open `AecApo.sln` in Visual Studio 2026 and build `Release|x64`, or run:
  `& 'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe' AecApo.sln /p:Configuration=Release /p:Platform=x64 /m`
- MSBuild invokes CMake to build SpeexDSP and RNNoise into `build\speexdsp` and `build\rnnoise`.

## Install and choose a microphone

Run `installer\build-setup.ps1 -NoTimestamp` after building Release to create a private, offline-signed `build\installer\Aec3ApoSetup.exe`. Setup needs elevation, trusts the test certificate in the machine Root and TrustedPublisher stores, and may briefly interrupt audio.

- **Windows audio enhancements** registers the Effect Pack with its device and removes earlier direct attachments. Choose Aec3Apo in **Settings → System → Sound → Microphone → Audio enhancements**.
- **Attach to a microphone** works when Settings hides the effect. Setup enables audio enhancements on that endpoint, saves its prior settings, and refuses to replace a different mode effect or composite chain. Only direct attachment adds machine-wide APO and COM registrations.
- Reopen setup to change microphones or repair the installation. Uninstall from Installed apps or use `/uninstall`. Setup restores the settings it changed and removes trust it added. If a device cannot be restored, reconnect it and retry.

For unattended installs use `/quiet /attach` for the default communications microphone, `/quiet /endpoint "<id>"` for a specific device, or `/quiet` alone for Windows-managed selection. Exit codes are 0 for success, 3010 for reboot required, 1602 for cancellation, 1603 for failure, and 1604 for a driver installed with an attachment or verification problem. See `%TEMP%\Aec3ApoSetup.log`.

For development, use `installer\sign-install.ps1` and `installer\uninstall.ps1` in elevated PowerShell. Direct attachment uses `-AttachToMicrophone` and optionally `-EndpointId`. The development installer defaults to machine trust and exports a private test PFX. Keep it local.

## Check the active stream

```powershell
$fx = "$env:ProgramFiles\Aec3Apo\Package\AecEndpointFx.exe"
& $fx status --all
& $fx diagnose
```

`status --all` lists registrations, device IDs, and current bindings without opening the microphone. `diagnose` opens the default communications microphone for 1.5 seconds without saving samples. Pass an endpoint ID to inspect a different microphone.

Windows reports effects across all providers. Look for **Aec3Apo Communications** to confirm this APO is processing audio. During playback, the render frame and match counts should increase. Zero reference packets during silence are normal. Counters are available while the processing graph is active and contain no audio.

## Audio pipeline

The APO processes Default, Communications, and Speech modes. It accepts up to 16 input channels at 8, 16, 32, or 48 kHz. A bounded queue pairs each 10 ms capture frame with an unused render reference within 120 ms of the target timestamp. A playback gap resets reference assembly. When references stop, the APO feeds silence to the 300 ms SpeexDSP filter until the echo tail drains, then skips echo cancellation.

For 48 kHz capture, an extra stage looks for delayed copies of the speaker signal left in the SpeexDSP output at playback start and on sudden bursts. It subtracts only strongly correlated components and pauses for 300 ms on signs of near-end speech. It adds no buffering and leaves the adaptive filter's learning unchanged.

RNNoise suppresses noise at 48 kHz, followed by causal voice equalization and compression. The APO reports 30 ms of processing latency at 48 kHz, plus resampling delay at other rates. RAW bypasses all processing and reports zero latency.

## Smoke checks

- `tests\smoke\run-smoke.ps1` runs the offline DLL harness without installing the driver. It reports latency, average and worst callback time, echo reduction, near-end preservation, and double talk. It checks RAW passthrough, at least 10 dB improvement over the no-reference control and at most 6 dB near-end loss.
- `tests\smoke\run-smoke.ps1 -Live` **plays speech twice and records the default communications microphone**. Run the offline check first to prepare the speech file. Recordings and measurements go to a new `build\smoke\live-…` folder. The Communications versus RAW level difference includes all processing and room noise. Use the offline control to isolate AEC.
