<#
.SYNOPSIS
Checks a portable Windows zip made by "cpack --preset windows-package" before it is released.

.DESCRIPTION
Extracts the zip to a temporary folder and checks its contents, the executable's version, that every DLL the
binaries import is in the package or part of Windows, and that the app plays a replay file with nothing but
Windows on PATH. Needs dumpbin and cmake, so run it from a Visual Studio developer prompt.

.EXAMPLE
.\tools\check_release_package.ps1 -Package build\windows-package\capture-viewer-0.1.0-windows-x64.zip -Version 0.1.0
#>
param(
    [Parameter(Mandatory)] [string]$Package,
    [Parameter(Mandatory)] [string]$Version
)

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path $PSScriptRoot
$cmake = (Get-Command cmake.exe).Source
$dumpbin = (Get-Command dumpbin.exe).Source
$extractFolder = Join-Path ([IO.Path]::GetTempPath()) "capture-viewer-package-$([Guid]::NewGuid())"
$savedPath = $env:PATH

try {
    Expand-Archive $Package $extractFolder

    $topLevel = @(Get-ChildItem $extractFolder)
    $expectedFolder = [IO.Path]::GetFileNameWithoutExtension($Package)
    if ($topLevel.Count -ne 1 -or $topLevel[0].Name -ne $expectedFolder) {
        throw "Expected one top-level folder $expectedFolder, found: $($topLevel.Name -join ', ')"
    }
    $folder = $topLevel[0].FullName

    foreach ($name in 'capture_viewer.exe', 'SDL3.dll', 'vcruntime140.dll', 'quirks.json', 'LICENSE',
        'THIRD_PARTY_NOTICES.txt', 'licenses\cimgui.txt', 'licenses\cjson.txt', 'licenses\ffmpeg.txt',
        'licenses\fsr1.txt', 'licenses\imgui.txt', 'licenses\sdl3.txt') {
        if (-not (Test-Path (Join-Path $folder $name))) {
            throw "$name is missing from the package"
        }
    }
    if (Get-ChildItem $folder -Recurse -Filter *.pdb) {
        throw 'The package contains a PDB'
    }

    $executable = Join-Path $folder 'capture_viewer.exe'
    $productVersion = (Get-Item $executable).VersionInfo.ProductVersion
    if ($productVersion -ne $Version) {
        throw "capture_viewer.exe has version '$productVersion', expected '$Version'"
    }

    # A build machine has the Visual C++ runtime in System32, so finding a DLL there proves nothing for it.
    $system32 = Join-Path $env:SystemRoot 'System32'
    foreach ($binary in Get-ChildItem $folder -File | Where-Object Extension -in '.exe', '.dll') {
        $imports = & $dumpbin /nologo /dependents $binary.FullName |
            ForEach-Object { if ($_ -match '^\s+(\S+\.dll)\s*$') { $Matches[1] } }
        if ($LASTEXITCODE -ne 0) {
            throw "dumpbin failed on $($binary.Name)"
        }
        foreach ($import in $imports) {
            $isInPackage = Test-Path (Join-Path $folder $import)
            $isPartOfWindows = $import -match '^(api|ext)-ms-' -or ((Test-Path (Join-Path $system32 $import)) -and
                $import -notmatch '^(vcruntime|msvcp|concrt|vccorlib|vcomp)')
            if (-not ($isInPackage -or $isPartOfWindows)) {
                throw "$($binary.Name) needs $import, which is neither in the package nor part of Windows"
            }
        }
    }

    $env:PATH = $system32
    $env:SDL_AUDIO_DRIVER = 'dummy'
    & $cmake "-DAPP=$executable" -DFRAME_RATE=30 -DSECONDS=3 `
        "-DREPLAY_FILE=$repositoryRoot\tests\data\replay_nv12_64x36_30fps_tone.avi" `
        "-DEXPECT_LOG=Capture Viewer $Version, settings folder 'capture-viewer'" `
        -P "$repositoryRoot\tests\run_replay.cmake"
    if ($LASTEXITCODE -ne 0) {
        throw 'The packaged app failed the replay run'
    }
    Write-Host "Package check passed: $Package"
}
finally {
    $env:PATH = $savedPath
    Remove-Item Env:SDL_AUDIO_DRIVER -ErrorAction SilentlyContinue
    if (Test-Path $extractFolder) {
        Remove-Item $extractFolder -Recurse -Force
    }
}
