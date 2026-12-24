param(
    [string]$Configuration = "Release",
    [string]$Platform = "x64",
    [string]$RepoRoot = (Join-Path $PSScriptRoot "..\.."),
    [string]$DllPath,
    [string]$OutputDir,
    [switch]$Live
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path
if (-not $DllPath) {
    $DllPath = Join-Path $RepoRoot "build\$Platform\$Configuration\AecApo.dll"
}
if (-not $OutputDir) {
    $OutputDir = Join-Path $RepoRoot "build\smoke"
}
if (-not $Live -and -not (Test-Path -LiteralPath $DllPath)) {
    throw "Built DLL not found: $DllPath. Build $Configuration|$Platform first or pass -DllPath."
}
New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null

function Find-VcVars {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $installPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($installPath) {
            $candidate = Join-Path $installPath "VC\Auxiliary\Build\vcvars64.bat"
            if (Test-Path -LiteralPath $candidate) {
                return $candidate
            }
        }
    }
    throw "vcvars64.bat not found. Install Visual Studio with Desktop development with C++."
}

# Speech fixtures: two different voices so far-end echo and near-end talk are distinguishable.
function New-SpeechWav {
    param(
        [Parameter(Mandatory=$true)][string]$Path,
        [Parameter(Mandatory=$true)][string]$Voice,
        [Parameter(Mandatory=$true)][string]$Text
    )

    if (Test-Path -LiteralPath $Path) {
        return
    }

    Add-Type -AssemblyName System.Speech
    $synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
    try {
        $synth.SelectVoice($Voice)
        $format = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(48000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
        $synth.SetOutputToWaveFile($Path, $format)
        $synth.Speak($Text)
    } finally {
        $synth.Dispose()
    }
}

$farWav = Join-Path $OutputDir "far-speech.wav"
if ($Live) {
    if (-not (Test-Path -LiteralPath $farWav)) {
        throw "Run the offline smoke check first to prepare $farWav."
    }
    $liveDir = New-Item -ItemType Directory -Path (Join-Path $OutputDir ("live-" + (Get-Date -Format yyyyMMdd-HHmmss)))
    $vcvars = Find-VcVars
    $source = Join-Path $PSScriptRoot "LiveAecCheck.cpp"
    $exe = Join-Path $OutputDir "LiveAecCheck.exe"
    $compile = "`"$vcvars`" >nul 2>&1 && cl /nologo /std:c++20 /EHsc /O2 /W4 /WX /DUNICODE /D_UNICODE /DNOMINMAX " +
        "/Fo`"$OutputDir\\`" /Fe`"$exe`" `"$source`" ole32.lib propsys.lib"
    cmd /c $compile
    if ($LASTEXITCODE -ne 0) { throw "Failed to build the live check." }
    Write-Host "Playing speech twice and recording the communications microphone to $($liveDir.FullName)"
    & $exe $farWav $liveDir.FullName | Tee-Object -FilePath (Join-Path $liveDir.FullName "result.txt")
    exit $LASTEXITCODE
}
$nearWav = Join-Path $OutputDir "near-speech.wav"
New-SpeechWav -Path $farWav -Voice "Microsoft David Desktop" -Text ("The match starts in thirty seconds. Grab the long range rifle and hold the north tower. " +
    "If they push through the canal, fall back to the bridge and wait for the second squad. " +
    "Remember that the objective flips every two minutes, so keep an eye on the timer and call out anything you see on the left flank. " +
    "We have one revive left, so do not take risky fights unless the whole team is ready.")
New-SpeechWav -Path $nearWav -Voice "Microsoft Zira Desktop" -Text ("Copy that, I am moving to the tower now. I can see two players near the warehouse and one more behind the red container. " +
    "My shield is low, so give me a few seconds to recharge before we go in. " +
    "Can someone drop extra ammunition next to the stairs? I am almost out and the next wave is coming soon. " +
    "Okay, I am ready, let us take the bridge together on three.")

$harnessSource = Join-Path $PSScriptRoot "AecSmokeTest.cpp"
$harnessExe = Join-Path $OutputDir "AecSmokeTest.exe"
$vcvars = Find-VcVars
$compile = "`"$vcvars`" >nul 2>&1 && cl /nologo /std:c++20 /EHsc /O2 /W4 /WX /DUNICODE /D_UNICODE /DNOMINMAX " +
    "/Fo`"$OutputDir\\`" /Fe`"$harnessExe`" `"$harnessSource`" ole32.lib audiomediatypecrt.lib"
cmd /c $compile
if ($LASTEXITCODE -ne 0) {
    throw "Failed to build the smoke test harness."
}

& $harnessExe $DllPath $farWav $nearWav $OutputDir
$exitCode = $LASTEXITCODE
Write-Host "Processed audio written to $OutputDir"
exit $exitCode
