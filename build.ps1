<#
.SYNOPSIS
Configures and builds Capture Viewer on Windows in one step, and optionally runs it.

.DESCRIPTION
Enters the Visual Studio (2022 or later) x64 developer environment if the shell is not already in one,
points VCPKG_ROOT at a standalone vcpkg (the developer environment replaces it with the
Visual Studio bundled vcpkg), then configures and builds the windows-debug or windows-release preset.

vcpkg is looked up in this order: -VcpkgRoot, CAPTURE_VIEWER_VCPKG_ROOT, VCPKG_ROOT as set before
this script entered the developer environment, the folder of a vcpkg.exe on PATH, D:\vcpkg, C:\vcpkg,
C:\src\vcpkg, $HOME\vcpkg.

.EXAMPLE
.\build.ps1
.\build.ps1 -Run
.\build.ps1 -Config Release -Run --device ShadowCast
#>
# Positional binding off, so arguments after the named ones go to AppArguments, never to -Config.
[CmdletBinding(PositionalBinding = $false)]
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Config = 'Debug',
    [switch]$Run,
    [string]$VcpkgRoot = $env:CAPTURE_VIEWER_VCPKG_ROOT,
    # Everything after the named parameters is passed to capture_viewer.exe with -Run.
    # No "--" separator: powershell -File (and so build.cmd) rejects it.
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$AppArguments
)

$ErrorActionPreference = 'Stop'

function Test-VcpkgRoot([string]$Path) {
    return $Path -and (Test-Path (Join-Path $Path 'scripts\buildsystems\vcpkg.cmake'))
}

function Assert-ExitCode([string]$Description) {
    if ($LASTEXITCODE -ne 0) {
        throw "$Description failed with exit code $LASTEXITCODE."
    }
}

# Read before entering the developer environment, which overwrites VCPKG_ROOT.
$inheritedVcpkgRoot = $env:VCPKG_ROOT

$visualStudioPath = $env:VSINSTALLDIR
if (-not $env:VSCMD_VER) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        throw "vswhere.exe not found at $vswhere. Install Visual Studio 2022 or later with the C++ desktop workload."
    }
    $visualStudioPath = & $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $visualStudioPath) {
        throw 'No Visual Studio install with the x64 C++ tools found.'
    }
    # Enter-VsDevShell calls vswhere by name.
    $env:PATH = "$(Split-Path $vswhere);$env:PATH"
    Import-Module (Join-Path $visualStudioPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $visualStudioPath -SkipAutomaticLocation `
        -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}

# The developer environment's VCPKG_ROOT and PATH name the bundled copy, so skip it.
$bundledVcpkg = if ($visualStudioPath) { Join-Path $visualStudioPath 'VC\vcpkg' } else { $null }
function Test-StandaloneVcpkg([string]$Path) {
    return $Path -and $Path.TrimEnd('\') -ne $bundledVcpkg
}
# [string] turns an empty result into '': Windows PowerShell 5.1 stops piping $candidates at an empty-pipeline value.
$vcpkgOnPath = [string](Get-Command vcpkg.exe -All -ErrorAction SilentlyContinue |
    ForEach-Object { Split-Path $_.Source } | Where-Object { Test-StandaloneVcpkg $_ } | Select-Object -First 1)
$candidates = @(
    $VcpkgRoot,
    $(if (Test-StandaloneVcpkg $inheritedVcpkgRoot) { $inheritedVcpkgRoot }),
    $vcpkgOnPath,
    'D:\vcpkg',
    'C:\vcpkg',
    'C:\src\vcpkg',
    (Join-Path $HOME 'vcpkg')
)
$resolvedVcpkgRoot = $candidates | Where-Object { Test-VcpkgRoot $_ } | Select-Object -First 1
if (-not $resolvedVcpkgRoot) {
    throw 'No standalone vcpkg found. Pass -VcpkgRoot <path> or set CAPTURE_VIEWER_VCPKG_ROOT.'
}
$env:VCPKG_ROOT = $resolvedVcpkgRoot
Write-Host "Using vcpkg at $resolvedVcpkgRoot"

$preset = "windows-$($Config.ToLower())"

# Use the Visual Studio Ninja: another ninja.exe (msys64) can crash under MSVC.
# -DCMAKE_MAKE_PROGRAM replaces a bad ninja already saved in the cache. PATH covers a configure
# that CMake re-runs after resetting the cache, which drops -D values.
$configureArguments = @('--preset', $preset)
if ($visualStudioPath) {
    $visualStudioNinjaFolder = Join-Path $visualStudioPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
    $visualStudioNinja = Join-Path $visualStudioNinjaFolder 'ninja.exe'
    if (Test-Path $visualStudioNinja) {
        $env:PATH = "$visualStudioNinjaFolder;$env:PATH"
        $configureArguments += "-DCMAKE_MAKE_PROGRAM=$visualStudioNinja"
    }
}

Push-Location $PSScriptRoot
try {
    cmake @configureArguments
    Assert-ExitCode 'Configure'
    cmake --build --preset $preset
    Assert-ExitCode 'Build'

    if ($Run) {
        & "build\$preset\capture_viewer.exe" @AppArguments
        exit $LASTEXITCODE
    }
}
finally {
    Pop-Location
}
