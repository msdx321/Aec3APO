# Aec3Apo

I kicked off this project because I wanted hands-free gaming and chat without living in my earphones.

Aec3Apo is a Windows Audio Processing Object (APO) for capture endpoints (microphones). It applies acoustic echo cancellation using WebRTC AEC3, noise suppression using RNNoise, and low-latency voice enhancement. Processed output is mono. RAW capture preserves the original channels and samples.

## Build requirements

- Windows 11 x64 build 26100 or later for installation.
- Visual Studio 2026 (v18) with Desktop development with C++.
- Windows Driver Kit 28000. The NuGet package target is `Microsoft.Windows.WDK.x64` `10.0.28000.1839`; an installed SDK/WDK `10.0.28000.0` is used as the local fallback.
- CMake 3.20+ (for the AEC3, SpeexDSP and RNNoise helper builds)

Submodules
- `git submodule update --init --recursive`

RNNoise model
- `rnnoise_model\\rnnoise_data.c` and `rnnoise_model\\rnnoise_data.h` must exist (built into rnnoise.lib).

Build (x64)
- Open `AecApo.sln` in Visual Studio 2026 and build `Release|x64`, or run:
  `& 'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe' AecApo.sln /p:Configuration=Release /p:Platform=x64 /m`
- MSBuild invokes CMake to build AEC3, SpeexDSP and RNNoise into `build\aec3`, `build\speexdsp` and `build\rnnoise`. SpeexDSP is only used for resampling.

## Install and choose a microphone

Run `installer\build-setup.ps1 -NoTimestamp` after building Release to create a private, offline-signed `build\installer\Aec3ApoSetup.exe`. Setup needs elevation, trusts the test certificate in the machine Root and TrustedPublisher stores, and may briefly interrupt audio.

The setup build also restores NuGet packages and builds the WinUI 3 settings app from `settings\Aec3ApoSettings.vcxproj`. Only the settings app needs the shared [Windows App Runtime 2.7.2 (x64)](https://learn.microsoft.com/en-us/windows/apps/windows-app-sdk/downloads) and the x64 Visual C++ runtime. The installer leaves shared runtimes in place.

- **Windows audio enhancements** registers the Effect Pack with its device and removes earlier direct attachments. Choose Aec3Apo in **Settings → System → Sound → Microphone → Audio enhancements**.
- **Attach to a microphone** works when Settings hides the effect. Setup enables audio enhancements on that endpoint, saves its prior settings, and refuses to replace a different mode effect or composite chain. Only direct attachment adds machine-wide APO and COM registrations.
- Reopen setup to change microphones or repair the installation. Uninstall from Installed apps or use `/uninstall`. Setup restores the settings it changed and removes trust it added. If a device cannot be restored, reconnect it and retry.

For unattended installs use `/quiet /attach` for the default communications microphone, `/quiet /endpoint "<id>"` for a specific device, or `/quiet` alone for Windows-managed selection. Exit codes are 0 for success, 3010 for reboot required, 1602 for cancellation, 1603 for failure, and 1604 for a driver installed with an attachment or verification problem. See `%TEMP%\Aec3ApoSetup.log`.

## Adjust microphone processing

Select **Aec3Apo** under **Audio enhancements**, expand the row and open **More settings**. Changes apply immediately and are saved for that microphone. **Restore defaults** resets all three effects and their levels for this microphone and turns diagnostics off.

- **Echo cancellation** and **Noise suppression** each mix the processed signal with the time-aligned input to that stage. Both default to 100%. Switching a stage off bypasses its output and keeps its saved mix. Both processors keep running to maintain timing and avoid replaying buffered audio when re-enabled.
- **Voice Enhancer** applies output gain before the limiter (default +1.5 dB). Lowering the compressor threshold (default −18 dBFS) brings more of the voice under 2:1 compression.

## Check the active stream

Turn on **Stream diagnostics** in **More settings** and keep the window open to see the applied settings and capture frame counts. Diagnostics are off by default. Unchecking the box or closing the window stops counting frames, timing callbacks and polling for updates.

```powershell
$fx = "$env:ProgramFiles\Aec3Apo\Package\AecEndpointFx.exe"
& $fx status --all
& $fx diagnose
```

`status --all` lists registrations, device IDs, and current bindings without opening the microphone. `diagnose` opens the default communications microphone for 1.5 seconds without saving samples. Pass an endpoint ID to inspect a different microphone.

Windows reports effects across all providers. With diagnostics enabled, look for **Aec3Apo Communications** to confirm this APO is processing audio. During playback, the render frame and match counts should increase. Zero reference packets during silence are normal. Counters contain no audio.

## Audio pipeline

The APO processes Default, Communications, and Speech modes. It accepts up to 16 input channels at 8, 16, 32, or 48 kHz. A bounded queue pairs each 10 ms capture frame with an unused render reference within 120 ms of the target timestamp. A playback gap resets reference assembly. Without a matching reference, the APO feeds silence so that AEC3 can keep tracking the echo delay.

AEC3 comes from the `webrtc-audio-processing` 2.1 package, and only the canceller is built. Its default settings cut the near-end voice during double talk, so `src\Aec3.cpp` carries tuned values chosen on recorded speaker echo. They remove most echo within the first second of playback and leave the voice intact when headphones produce no echo.

RNNoise suppresses noise at 48 kHz, followed by causal voice equalization and compression. The APO reports 41 ms of processing latency at 48 kHz, plus resampling delay at other rates. RAW bypasses all processing and reports zero latency.

## Smoke checks

- `tests\smoke\run-smoke.ps1` runs the offline DLL harness without installing the driver. It reports latency, average and worst callback time, echo reduction, near-end preservation, and double talk. It checks RAW passthrough, at least 10 dB improvement over the no-reference control and at most 6 dB near-end loss.
- `tests\smoke\run-smoke.ps1 -Live` **plays speech twice and records the default communications microphone**. Run the offline check first to prepare the speech file. Recordings and measurements go to a new `build\smoke\live-…` folder. The Communications versus RAW level difference includes all processing and room noise. Use the offline control to isolate AEC.
