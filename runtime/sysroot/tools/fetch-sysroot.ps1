<#
.SYNOPSIS
Downloads the Android 7.0 armeabi-v7a system image and rebuilds the bionic
sysroot from it.

.DESCRIPTION
The actual extraction lives in fetch-sysroot.sh so the Windows and Linux paths
cannot drift. This wrapper finds the SDK, makes sure the image is installed,
then runs the shell script through WSL (which supplies debugfs from e2fsprogs).

.EXAMPLE
  pwsh tools/fetch-sysroot.ps1
#>
[CmdletBinding()]
param(
    [string]$Sdk
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$repo = Split-Path -Parent (Split-Path -Parent $root)

$ImagePackage = 'system-images;android-24;default;armeabi-v7a'
$ImageRelative = 'system-images\android-24\default\armeabi-v7a'

function Find-Sdk {
    param([string]$Explicit)
    if ($Explicit) { return $Explicit }
    if ($env:ANDROID_SDK_ROOT) { return $env:ANDROID_SDK_ROOT }
    if ($env:ANDROID_HOME) { return $env:ANDROID_HOME }
    $properties = Join-Path $repo 'local.properties'
    if (Test-Path $properties) {
        foreach ($line in Get-Content $properties) {
            if ($line -match '^\s*sdk\.dir\s*=\s*(.+)$') {
                return $Matches[1].Replace('\\', '\').Trim()
            }
        }
    }
    throw 'Android SDK not found. Pass -Sdk or set ANDROID_SDK_ROOT.'
}

$Sdk = Find-Sdk -Explicit $Sdk
$image = Join-Path $Sdk "$ImageRelative\system.img"

if (-not (Test-Path $image)) {
    $sdkManager = Join-Path $Sdk 'cmdline-tools\latest\bin\sdkmanager.bat'
    if (-not (Test-Path $sdkManager)) {
        throw "Missing $image and no sdkmanager at $sdkManager."
    }
    Write-Host "Installing $ImagePackage ..."
    & $sdkManager $ImagePackage
    if ($LASTEXITCODE -ne 0) { throw 'sdkmanager failed.' }
}

$script = Join-Path $PSScriptRoot 'fetch-sysroot.sh'
$scriptWsl = (& wsl.exe wslpath -a ($script -replace '\\', '/')) 2>$null
$sdkWsl = (& wsl.exe wslpath -a ($Sdk -replace '\\', '/')) 2>$null
if ($LASTEXITCODE -ne 0 -or -not $scriptWsl -or -not $sdkWsl) {
    throw 'wslpath failed. Is WSL installed?'
}

& wsl.exe env "ANDROID_SDK_ROOT=$($sdkWsl.Trim())" bash ($scriptWsl.Trim())
if ($LASTEXITCODE -ne 0) { throw 'fetch-sysroot.sh failed.' }
