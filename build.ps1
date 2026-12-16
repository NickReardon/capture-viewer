<#
.SYNOPSIS
Configures and builds Capture Viewer on Windows in one step, and optionally runs it.

.DESCRIPTION
Enters the Visual Studio 2022 x64 developer environment if the shell is not already in one,
points VCPKG_ROOT at a standalone vcpkg (the developer environment replaces it with the
Visual Studio bundled vcpkg), then configures and builds the windows-debug or windows-release preset.

vcpkg is looked up in this order: -VcpkgRoot, CAPTURE_VIEWER_VCPKG_ROOT, VCPKG_ROOT as set before
this script entered the developer environment, C:\vcpkg, C:\src\vcpkg, $HOME\vcpkg.

.EXAMPLE
.\build.ps1
.\build.ps1 -Run
.\build.ps1 -Config Release -Run -- --device ShadowCast
#>
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Config = 'Debug',
    [switch]$Run,
    [string]$VcpkgRoot = $env:CAPTURE_VIEWER_VCPKG_ROOT,
    # Everything after the named parameters is passed to capture_viewer.exe with -Run.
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
        throw "vswhere.exe not found at $vswhere. Install Visual Studio 2022 with the C++ desktop workload."
    }
    $visualStudioPath = & $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $visualStudioPath) {
        throw 'No Visual Studio install with the x64 C++ tools found.'
    }
    Import-Module (Join-Path $visualStudioPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $visualStudioPath -SkipAutomaticLocation `
        -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}

# A VCPKG_ROOT inherited from an existing developer shell is the bundled copy, so skip it there.
$bundledVcpkg = if ($visualStudioPath) { Join-Path $visualStudioPath 'VC\vcpkg' } else { $null }
$candidates = @(
    $VcpkgRoot,
    $(if ($inheritedVcpkgRoot -and $inheritedVcpkgRoot.TrimEnd('\') -ne $bundledVcpkg) { $inheritedVcpkgRoot }),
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
$configureArguments = @('--preset', $preset)

# Pin the Visual Studio Ninja: another ninja.exe earlier on PATH (msys64) can crash under MSVC.
if ($visualStudioPath) {
    $visualStudioNinja = Join-Path $visualStudioPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
    if (Test-Path $visualStudioNinja) {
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
