# Helpers shared by sign-install.ps1 and uninstall.ps1 for attaching the APO to capture
# endpoints. Dot-source this file.

function Get-InfStringValue {
    param(
        [Parameter(Mandatory=$true)]
        [string]$Path,
        [Parameter(Mandatory=$true)]
        [string]$Name,
        # For keys such as DriverVer whose value is not a quoted string.
        [switch]$Unquoted
    )

    $valuePattern = if ($Unquoted) { '([^;\r\n]*?)\s*(;.*)?$' } else { '"([^"]*)"' }
    $match = Select-String -LiteralPath $Path -Pattern ('^\s*' + [regex]::Escape($Name) + '\s*=\s*' + $valuePattern) |
        Select-Object -First 1
    if (-not $match) {
        throw "$Name not found in $Path."
    }
    return $match.Matches[0].Groups[1].Value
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
