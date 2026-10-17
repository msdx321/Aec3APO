# Aec3Apo

I kicked off this project because I wanted hands-free gaming and chat without living in my earphones.

Aec3Apo is a Windows Audio Processing Object (APO) for capture endpoints (microphones). It applies acoustic echo cancellation using SpeexDSP, noise suppression using RNNoise, and low-latency voice enhancement. The APO outputs mono audio.

Prereqs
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

Setup program
- After building `Release|x64`, run `installer\build-setup.ps1` (no elevation needed). It signs the driver catalog with the test certificate from your user store (creating `CN=AEC3APO Test` if needed, or pass `-PfxPath`), embeds the package and the public certificate, and writes a signed `build\installer\Aec3ApoSetup.exe`. Pass `-NoTimestamp` to sign offline.
- `Aec3ApoSetup.exe` asks for elevation, trusts the test certificate in the machine Root and TrustedPublisher stores, installs the component and extension packages, removes stale effect pack devices and older driver packages, restarts the audio services, and registers in Apps & features. Then choose Aec3Apo under Settings > System > Sound > (microphone) > Audio enhancements.
- The install dialog has an opt-in checkbox (`/attach` on the command line) that also sets the APO as the default communications microphone's mode effect, for Windows builds whose Settings does not offer the enhancement. Without it, any earlier direct attachment is removed.
- Uninstall from Apps & features, or run `Aec3ApoSetup.exe /uninstall`. It detaches the APO from every microphone, removes the packages, devices, and APO registration, and removes the certificate only if setup added it. Files still in use are deleted at the next restart.
- `/quiet` runs either mode without UI. Exit codes: 0 success, 3010 reboot required, 1602 cancelled, 1603 failed. Each run appends to `%TEMP%\Aec3ApoSetup.log`.
- On some Windows builds the Settings page for microphones does not show its Advanced section, and with it Audio enhancements; use the attach option there.

Install from a dev build (testing)
- Run PowerShell as Administrator.
- `installer\sign-install.ps1` copies the built DLL, signs the catalog, installs the driver, and removes driver packages and effect pack devices left by earlier installs.
- `-AttachToMicrophone` also sets the APO as a capture endpoint's mode effect (`PKEY_FX_ModeEffectClsid`) through `installer\AecEndpointFx.cpp`. It targets the default communications microphone; pass `-EndpointId` to pick another. `AecEndpointFx list` shows capture endpoint ids and their current mode effect. Neither the script nor setup replaces a mode effect that belongs to another APO.
- If `-PfxPath` is omitted, `installer\sign-install.ps1` creates a self-signed test cert, exports it to `installer\aec3apo_test.pfx`, and trusts it for the current user.
- `installer\uninstall.ps1` detaches the APO from every capture endpoint and removes the packages, devices, and registration.

Notes
- The APO registers as an Effect Pack targeting capture endpoints (microphones).
- SpeexDSP handles AEC; RNNoise denoising runs at 48 kHz with resampling when needed.
- Output is mono; input supports up to 16 channels.

Audio pipeline and tuning
- The realtime pipeline is capture frame assembly, Speex echo cancellation, RNNoise denoise, then voice enhancement. RNNoise's VAD output is ignored; it does not gate or attenuate speech.
- The default voice profile removes rumble below 70 Hz, adds 1.8 dB of body at 170 Hz and 0.8 dB of presence at 2.4 kHz, smooths sibilance at 16 kHz and higher with at most 3 dB of high-band attenuation, then applies gentle 2:1 compression with a 0.98 soft ceiling.
- Voice enhancement is causal and allocation-free, so it adds no algorithmic latency. Windows RAW mode bypasses this stage.
- Render loopback is assembled into timestamped 10 ms mono frames. Capture is assembled the same way, so AEC reference lookup is based on the QPC for the actual capture frame.
- Speex preprocess denoise is disabled by default. RNNoise owns noise suppression, which avoids stacked suppressors causing cutoff, pumping, or extra speech damage.
- Each capture frame is paired with the render frame that starts within one frame (10 ms) after it. Speex models echo as a causal filter of the reference, so the reference must never lag the echo; this small lead uses a little of the 300 ms adaptive filter tail, which then absorbs the actual acoustic and device delay (about 0 to 250 ms). If no render frame is within 120 ms of that target, the capture frame skips AEC.
- When the render endpoint runs at a different rate, the reference is resampled at Speex's default quality and its timestamps are corrected for the resampler latency. The higher-latency maximum quality resampler is kept for the voice path only.

Smoke test
- `tests\smoke\run-smoke.ps1` builds a small harness, loads the built `AecApo.dll` through `DllGetClassObject`, and drives the APO with Windows TTS speech as far-end loopback plus a simulated room echo on the capture side. It needs no admin rights and no driver install.
- Each echo scenario reports ERLE (echo energy in vs. out after a 4 s warmup) and is compared with a control run that gets no render reference, so the AEC contribution is separated from RNNoise and the voice enhancer. Scenarios cover 0 to 200 ms echo delays, render and capture periods out of phase, RAW mode, 3 ms engine periods, a 16 kHz mic with a 48 kHz render endpoint, near-end only, and double talk.
- The script exits nonzero if any reference scenario beats its control by less than 10 dB or near-end speech loses more than 6 dB. Processed audio is written to `build\smoke` for listening.
- Pass `-Configuration Debug` to test the Debug build.
- `tests\smoke\LiveAecCheck.cpp` checks the installed APO with real hardware: it plays the far-end speech on the default communications speaker while recording the default communications microphone, once in Communications mode (Windows feeds the loopback to the AEC) and once in Default mode, and reports the echo level of each. Run it after `run-smoke.ps1` has generated `build\smoke\far-speech.wav`; it plays audio out loud. While it runs, `tasklist /m AecApo.dll` from an elevated prompt should list `audiodg.exe`.
