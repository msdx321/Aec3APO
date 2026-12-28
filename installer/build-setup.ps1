# Builds build\installer\Aec3ApoSetup.exe: a self-contained installer that embeds the
# signed driver package and the public half of the test-signing certificate.
#
# Run after building Release|x64. No elevation is needed; the certificate is created in
# (or reused from) the current user's store and is only trusted machine-wide when the
# setup program runs.

param(
    [string]$Configuration = "Release",
    [string]$Platform = "x64",
    [string]$RepoRoot = (Join-Path $PSScriptRoot ".."),
    [string]$OutputDir,
    [string]$PfxPath,
    [string]$PfxPassword,
    [string]$CertSubject = "CN=AEC3APO Test",
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [switch]$NoTimestamp,
    [string]$Inf2CatOs = "10_X64"
)

$ErrorActionPreference = "Stop"

function Find-KitTool {
    param([Parameter(Mandatory=$true)][string]$ToolName, [string[]]$Architectures = @("x64", "x86"))

    $command = Get-Command $ToolName -ErrorAction SilentlyContinue
    if ($command) {
        return $command.Source
    }
    foreach ($root in @("${env:ProgramFiles(x86)}\Windows Kits\10\bin", "$env:ProgramFiles\Windows Kits\10\bin")) {
        if (-not (Test-Path -LiteralPath $root)) {
            continue
        }
        $versions = Get-ChildItem -LiteralPath $root -Directory | Where-Object { $_.Name -match '^\d+(\.\d+)+$' } |
            Sort-Object { [version]$_.Name } -Descending
        foreach ($version in $versions) {
            foreach ($arch in $Architectures) {
                $candidate = Join-Path $version.FullName "$arch\$ToolName"
                if (Test-Path -LiteralPath $candidate) {
                    return $candidate
                }
            }
        }
    }
    throw "$ToolName not found. Install the Windows Driver Kit."
}

function Invoke-Checked {
    param([Parameter(Mandatory=$true)][string]$FilePath, [Parameter(Mandatory=$true)][string[]]$ArgumentList)

    & $FilePath @ArgumentList
    if ($LASTEXITCODE -ne 0) {
        throw "$FilePath failed with exit code $LASTEXITCODE."
    }
}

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

# Builds AecEndpointFx.exe into $OutputDir and returns its path.
function Build-EndpointFxTool {
    param(
        [Parameter(Mandatory=$true)]
        [string]$OutputDir
    )

    New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
    $source = Join-Path $PSScriptRoot "AecEndpointFx.cpp"
    $exe = Join-Path $OutputDir "AecEndpointFx.exe"
    $vcvars = Find-VcVars
    $compile = "`"$vcvars`" >nul 2>&1 && cl /nologo /std:c++20 /EHsc /O2 /MT /W4 /WX /DUNICODE /D_UNICODE /DNOMINMAX " +
        "/Fo`"$OutputDir\\`" /Fe`"$exe`" `"$source`" ole32.lib propsys.lib advapi32.lib"
    cmd /c $compile | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to build $source."
    }
    return $exe
}

$RepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path
if (-not $OutputDir) {
    $OutputDir = Join-Path $RepoRoot "build\installer"
}
$stage = Join-Path $OutputDir "stage"
$setupSource = Join-Path $PSScriptRoot "setup"

$dll = Join-Path $RepoRoot "build\$Platform\$Configuration\AecApo.dll"
$objDir = Join-Path $RepoRoot "build\obj\$Platform\$Configuration"
$componentInf = Join-Path $objDir "aec3apo_component.inf"
$extensionInf = Join-Path $objDir "aec3apo_extension.inf"
foreach ($path in @($dll, $componentInf, $extensionInf)) {
    if (-not (Test-Path -LiteralPath $path)) {
        throw "$path not found. Build $Configuration|$Platform first."
    }
}

# Stage only the package files; Inf2Cat catalogs everything in the directory.
if (Test-Path -LiteralPath $stage) {
    Get-ChildItem -LiteralPath $stage -File | ForEach-Object { $_.Delete() }
}
New-Item -ItemType Directory -Force -Path $stage | Out-Null
Copy-Item -LiteralPath $dll, $componentInf, $extensionInf -Destination $stage

# Signing certificate: an explicit PFX, or the self-signed test certificate in the user store.
$signArgs = @("sign", "/fd", "SHA256")
if ($PfxPath) {
    $certificate = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($PfxPath, $PfxPassword)
    $signArgs += @("/f", $PfxPath)
    if ($PfxPassword) {
        $signArgs += @("/p", $PfxPassword)
    }
} else {
    $certificate = Get-ChildItem -Path "Cert:\CurrentUser\My" | Where-Object { $_.Subject -eq $CertSubject -and $_.HasPrivateKey } |
        Sort-Object NotAfter -Descending | Select-Object -First 1
    if (-not $certificate -or $certificate.NotAfter -lt (Get-Date).AddYears(1)) {
        $certificate = New-SelfSignedCertificate -Type CodeSigningCert -Subject $CertSubject -CertStoreLocation "Cert:\CurrentUser\My" -NotAfter (Get-Date).AddYears(10)
    }
    $signArgs += @("/sha1", $certificate.Thumbprint, "/s", "My")
}
if (-not $NoTimestamp) {
    $signArgs += @("/tr", $TimestampUrl, "/td", "SHA256")
}
Write-Host "Signing with $($certificate.Subject) ($($certificate.Thumbprint))"

# Catalog before staging the certificate, which is not part of the driver package.
$inf2cat = Find-KitTool -ToolName "Inf2Cat.exe" -Architectures @("x86", "x64")
$signtool = Find-KitTool -ToolName "signtool.exe"
Invoke-Checked -FilePath $inf2cat -ArgumentList @("/driver:$stage", "/os:$Inf2CatOs", "/uselocaltime")
Invoke-Checked -FilePath $signtool -ArgumentList ($signArgs + @((Join-Path $stage "aec3apo.cat")))
[IO.File]::WriteAllBytes((Join-Path $stage "aec3apo_test.cer"), $certificate.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))

# Version resource from the stamped component INF.
$endpointTool = Build-EndpointFxTool -OutputDir $OutputDir
Copy-Item -LiteralPath $endpointTool -Destination $stage
$match = Select-String -LiteralPath $componentInf -Pattern '^\s*DriverVer\s*=[^,;]*,\s*(\d+(?:\.\d+){3})\s*(;.*)?$' | Select-Object -First 1
if (-not $match) {
    throw "No four-part DriverVer found in $componentInf."
}
$version = $match.Matches[0].Groups[1].Value
$parts = $version -split '\.'

Copy-Item -LiteralPath (Join-Path $setupSource "Aec3ApoSetup.rc"), (Join-Path $setupSource "Aec3ApoSetup.manifest"), (Join-Path $setupSource "resource.h") -Destination $stage
Copy-Item -LiteralPath (Join-Path $RepoRoot "settings\Aec3Apo.ico") -Destination $stage
$exe = Join-Path $OutputDir "Aec3ApoSetup.exe"
$vcvars = Find-VcVars
$settings = Join-Path $stage "Aec3ApoSettings.exe"
$settingsOutput = Join-Path $RepoRoot "build\settings\$Platform\$Configuration"
$buildSettings = "`"$vcvars`" >nul 2>&1 && " +
    "MSBuild.exe `"$RepoRoot\settings\Aec3ApoSettings.vcxproj`" /restore /v:quiet /nologo " +
    "/p:Configuration=$Configuration /p:Platform=$Platform"
cmd /c $buildSettings
if ($LASTEXITCODE -ne 0) {
    throw "Failed to build the settings application."
}
foreach ($file in "Aec3ApoSettings.exe", "Aec3ApoSettings.pri", "App.xbf", "MainWindow.xbf", "Microsoft.WindowsAppRuntime.Bootstrap.dll") {
    Copy-Item -LiteralPath (Join-Path $settingsOutput $file) -Destination $stage
}
Invoke-Checked -FilePath $signtool -ArgumentList ($signArgs + @($settings))

$defines = "/d AEC_VERSION_MAJOR=$($parts[0]) /d AEC_VERSION_MINOR=$($parts[1]) /d AEC_VERSION_BUILD=$($parts[2]) /d AEC_VERSION_REVISION=$($parts[3]) /d AEC_VERSION_STRING=\`"$version\`""
$build = "`"$vcvars`" >nul 2>&1 && cd /d `"$stage`" && " +
    "rc /nologo $defines /fo Aec3ApoSetup.res Aec3ApoSetup.rc && " +
    "cl /nologo /std:c++20 /EHsc /O2 /MT /W4 /WX /DUNICODE /D_UNICODE /DNOMINMAX /Fo`"$stage\\`" /Fe`"$exe`" " +
    "`"$setupSource\Aec3ApoSetup.cpp`" Aec3ApoSetup.res " +
    "/link /SUBSYSTEM:WINDOWS /MANIFEST:NO setupapi.lib newdev.lib cfgmgr32.lib crypt32.lib shell32.lib comctl32.lib ole32.lib advapi32.lib propsys.lib user32.lib"
cmd /c $build
if ($LASTEXITCODE -ne 0) {
    throw "Failed to build the setup program."
}

Invoke-Checked -FilePath $signtool -ArgumentList ($signArgs + @($exe))
Write-Host "Built $exe (version $version)"
