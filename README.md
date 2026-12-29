# Aec3Apo

I built Aec3Apo so I could play games and chat over speakers without wearing earphones or sending game audio back to everyone in the call.

Aec3Apo runs in the Windows 11 microphone pipeline as an Audio Processing Object (APO). WebRTC AEC3 cancels speaker echo, RNNoise reduces background noise, and Voice Enhancer adjusts tone, sibilance and dynamics. You can tune each microphone separately in Windows Settings.

**Releases contain source code only.** Build and sign the installer on your own PC. The release workflow never needs your signing certificate or private key.

## Get the source

Download **`Aec3Apo-<version>-source.zip`** from [Releases](https://github.com/msdx321/Aec3APO/releases) and extract it. This archive includes all four submodules. GitHub's automatic **Source code (zip)** and **Source code (tar.gz)** downloads omit their contents.

Alternatively, clone the repository with its dependencies.

```powershell
git clone --recurse-submodules https://github.com/msdx321/Aec3APO.git
cd Aec3APO
```

If you already have a clone, run `git submodule update --init --recursive` after switching versions. The RNNoise model is included in `rnnoise_model`.

## Build locally

You need Windows 11 x64 build 26100 or later to install Aec3Apo. For the build, install the following tools.

- Visual Studio 2026 with **Desktop development with C++**, the v145 toolset and ATL for x64.
- Windows SDK and WDK 10.0.28000.0, including `Inf2Cat.exe` and `SignTool.exe`.
- [CMake 4.2 or newer](https://cmake.org/cmake/help/latest/generator/Visual%20Studio%2018%202026.html) for the Visual Studio 2026 generator.

Open **Developer PowerShell for VS 2026** in the source directory. Run each command after the previous one succeeds.

```powershell
msbuild .\AecApo.sln /restore /m /p:Configuration=Release /p:Platform=x64
.\installer\build-setup.ps1 -NoTimestamp
```

MSBuild builds the APO and its audio libraries. The second command restores the WinUI 3 packages, builds the settings app and endpoint tool, and produces **`build\installer\Aec3ApoSetup.exe`**.

The script reuses a local test signing certificate from `CurrentUser\My` when possible. It creates a new one if none matches or the selected certificate has less than a year left. To keep the same certificate across builds, use the same Windows account and retain its private key. Only the public certificate goes into the installer.

## Install and select a microphone

> [!IMPORTANT]
> Run only an installer you trust. Setup requires administrator privileges and adds its test certificate to the machine's **Trusted Root Certification Authorities** and **Trusted Publishers** stores if missing. It may briefly interrupt audio.

The settings app needs the [Windows App Runtime 2.7.2 (x64)](https://learn.microsoft.com/en-us/windows/apps/windows-app-sdk/downloads) and the [Visual C++ Redistributable (x64)](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist). Setup leaves these shared runtimes in place.

1. Run `build\installer\Aec3ApoSetup.exe` and select **Use Windows audio enhancements**.
2. Open **Settings → System → Sound** and select your microphone under **Input**.
3. Choose **Aec3Apo** under **Audio enhancements**. Expand the row and select **More settings**.

If Windows doesn't list Aec3Apo, run Setup again and select **Attach to** followed by your microphone's name. This enables enhancements on that device and saves its previous settings. Setup refuses to overwrite a conflicting effect. Choosing the Windows option again removes direct attachments.

## Tune your microphone

Changes take effect immediately and are saved for the selected microphone. All three effects start enabled.

| Control | Default | What to adjust |
| --- | ---: | --- |
| Echo cancellation mix | 100% | Keep it high if callers hear your speakers. Lower it to blend some of the original signal back in. |
| RNNoise mix | 100% | Lower it if RNNoise makes your voice sound unnatural. |
| Output gain | +1.5 dB | Raise or lower the voice level before the limiter. |
| Compressor threshold | −18 dBFS | Lower it to compress more of your voice at a 2:1 ratio. |

Turning off echo cancellation or noise suppression preserves its mix setting. Both processors keep running to maintain timing when you switch them back on. **Restore defaults** resets all controls for this microphone and turns diagnostics off.

Aec3Apo processes Default, Communications and Speech streams. Processed output is mono, with 41 ms of reported latency at 48 kHz. RAW capture preserves the original channels and samples with no added processing latency.

### Voice Enhancer

Choose a **Voice preset** to enable Voice Enhancer. Try **Intimate** for a close, warm voice, **Velvet** for a darker sound or **Broadcast** for clearer consonants. **Default** restores the original tone and compression. Switching presets keeps your output gain, echo cancellation and noise suppression settings. None of the presets change pitch.

| Preset | Warmth (170 Hz) | Low mids (350 Hz) | Presence (2.4 kHz) | Air (9 kHz) | De-ess threshold | Compressor threshold |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Default | +1.8 dB | 0 dB | +0.8 dB | 0 dB | −24 dBFS | −18 dBFS |
| Intimate | +2.6 dB | −1.5 dB | +0.3 dB | +1.0 dB | −29 dBFS | −20 dBFS |
| Velvet | +3.5 dB | −2.0 dB | −0.5 dB | 0 dB | −31 dBFS | −21 dBFS |
| Broadcast | +1.0 dB | −2.0 dB | +2.0 dB | +1.5 dB | −26 dBFS | −20 dBFS |

Open **Tone and de-essing** to fine-tune a preset. If your voice sounds boomy up close, reduce **Warmth**. For sharp S sounds, lower **De-ess threshold**. The de-esser reduces high frequencies by up to 3 dB. It runs at 16 kHz and above. **Air** applies to 32 and 48 kHz streams.

### Adaptive suppression

Choose a **Preset** under **Noise suppression** to enable RNNoise for this microphone. **Default** restores 100% RNNoise mix with adaptive suppression off. The three presets below enable adaptive suppression. Echo cancellation and Voice Enhancer keep their current settings. The selector shows **Custom** when the current settings differ from every preset.

| Preset | RNNoise mix | Speech threshold | Speech protection | Pause reduction | Hold | Fade out |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Natural voice | 85% | 35% | 40% | 6 dB | 300 ms | 250 ms |
| Gaming chat | 100% | 50% | 25% | 18 dB | 200 ms | 150 ms |
| Strong suppression | 100% | 65% | 10% | 30 dB | 150 ms | 100 ms |

You can also turn on **Adaptive suppression** manually. It uses RNNoise's speech probability to adjust the mix every 10 ms. This option starts off. With the defaults below, the mix drops from 100% to 75% during speech. After 200 ms without speech it returns to 100% over 150 ms, while background sound fades by an extra 12 dB.

| Control | Default | When to change it |
| --- | ---: | --- |
| Speech threshold | 50% | Lower it if soft words are missed. Raise it if background sounds trigger speech detection. |
| Speech protection | 25% | Increase it to blend in more of the original voice. The reduction is relative to the RNNoise mix. |
| Pause reduction | 12 dB | Increase it for quieter pauses. Set it to 0 dB to vary only the mix. |
| Hold time | 200 ms | Increase it to keep word endings and short pauses intact. |
| Fade out | 150 ms | Lengthen the transition if the room noise drops too abruptly. |

Turning noise suppression off or setting the mix to 0% bypasses both adaptive adjustments. Your settings are preserved.

## Check that it works

While an app is using the microphone, turn on **Stream diagnostics** in **More settings**. Each active stream shows its processing mode, sample rate and applied effects. **Copy** copies the current readings and device names. The capture count tracks microphone input, so it keeps increasing even when you turn an effect off.

- **Speech probability**, **Current mix** and **Reduction** show how speech detection changes the RNNoise mix and the extra attenuation during pauses.
- **Reference** shows the playback signal supplied to the echo canceller. During speaker playback, check the playback device and look for rising render and matched frame counts.
- **Matched** shows how often a reference frame was available within the timing window. A high match rate alone does not tell you how much echo was removed. Silence can increase the missing count.
- **APOProcess** shows mean and worst callback time in microseconds. The report also counts playback discontinuities, buffer overflows and underruns.

Diagnostics are off by default. Closing the window or clearing the checkbox stops frame counting, callback timing and polling.

For a command-line check, run the following in PowerShell.

```powershell
$fx = "$env:ProgramFiles\Aec3Apo\Package\AecEndpointFx.exe"
& $fx status --all
& $fx diagnose
```

`status --all` lists device IDs and bindings without opening a microphone. Keep **Stream diagnostics** enabled and the settings window open to include the same stream readings in the command output.

`diagnose` opens the default communications microphone for 1.5 seconds without saving samples. Pass a device ID after `diagnose` to check a different microphone.

<details>
<summary>Local audio checks for developers</summary>

After building the Release DLL, run `.\tests\smoke\run-smoke.ps1` for an offline check. It requires no driver installation and checks RAW passthrough, at least 10 dB of echo reduction against the no-reference control and at most 6 dB of near-end loss.

After installation, `.\tests\smoke\run-smoke.ps1 -Live` **plays speech twice and records the default communications microphone**. Run the offline check first to prepare the speech file. Recordings and measurements go to `build\smoke\live-…`.

</details>

## Repair or uninstall

Run Setup again to repair the installation or change microphones. To remove Aec3Apo, use **Settings → Apps → Installed apps** or run `Aec3ApoSetup.exe /uninstall`. Setup restores the device settings it changed and removes the certificate trust it added. If a microphone cannot be restored, reconnect it and retry.

<details>
<summary>Unattended installation and exit codes</summary>

| Setup arguments | Action |
| --- | --- |
| `/quiet` | Let Windows manage effect selection. |
| `/quiet /attach` | Attach to the default communications microphone. |
| `/quiet /endpoint "<id>"` | Attach to a specific microphone. |
| `/quiet /uninstall` | Remove Aec3Apo. |

Exit codes are `0` for success, `3010` for reboot required, `1602` for cancellation, `1603` for failure and `1604` when the driver installed but attachment or verification failed. See `%TEMP%\Aec3ApoSetup.log` for details.

</details>
