<#
.SYNOPSIS
Checks the executable built by the windows-package preset before it is released.

.DESCRIPTION
A release is this one file. Copies it alone into an empty folder and checks its version, that every DLL it imports is
part of Windows, and that it plays a replay file with nothing but Windows on PATH. Needs dumpbin and cmake, so run it
from a Visual Studio developer prompt.

.EXAMPLE
.\tools\check_release.ps1 -Executable build\windows-package\capture_viewer.exe -Version 0.1.0
#>
param(
    [Parameter(Mandatory)] [string]$Executable,
    [Parameter(Mandatory)] [string]$Version
)

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path $PSScriptRoot
$cmake = (Get-Command cmake.exe).Source
$dumpbin = (Get-Command dumpbin.exe).Source
$folder = Join-Path ([IO.Path]::GetTempPath()) "capture-viewer-release-$([Guid]::NewGuid())"
$savedPath = $env:PATH

try {
    $null = New-Item -ItemType Directory $folder
    $copy = Join-Path $folder 'capture_viewer.exe'
    # What a signed release has at its end. The app must run with it.
    [IO.File]::WriteAllBytes($copy, [IO.File]::ReadAllBytes((Resolve-Path $Executable)) + [byte[]]::new(64))

    $productVersion = (Get-Item $copy).VersionInfo.ProductVersion
    if ($productVersion -ne $Version) {
        throw "The executable has version '$productVersion', expected '$Version'"
    }

    # A build machine has the Visual C++ runtime in System32, so finding a DLL there proves nothing for it.
    $system32 = Join-Path $env:SystemRoot 'System32'
    $imports = & $dumpbin /nologo /dependents $copy | ForEach-Object { if ($_ -match '^\s+(\S+\.dll)\s*$') { $Matches[1] } }
    if ($LASTEXITCODE -ne 0) {
        throw 'dumpbin failed'
    }
    Write-Host "Imports: $($imports -join ', ')"
    foreach ($import in $imports) {
        if ($import -notmatch '^(api|ext)-ms-' -and (-not (Test-Path (Join-Path $system32 $import)) -or
                $import -match '^(vcruntime|msvcp|concrt|vccorlib|vcomp)')) {
            throw "The executable needs $import, which is not part of Windows"
        }
    }

    $env:PATH = $system32
    $env:SDL_AUDIO_DRIVER = 'dummy'
    & $cmake "-DAPP=$copy" -DFRAME_RATE=30 -DSECONDS=3 `
        "-DREPLAY_FILE=$repositoryRoot\tests\data\replay_nv12_64x36_30fps_tone.avi" `
        "-DEXPECT_LOG=Capture Viewer $Version, settings folder 'capture-viewer'" `
        -P "$repositoryRoot\tests\run_replay.cmake"
    if ($LASTEXITCODE -ne 0) {
        throw 'The executable failed the replay run'
    }

    # The app's own side of an update, on the real executable. tests/test_install.c covers the rest with a stand-in.
    $state = Join-Path $folder 'capture_viewer.update'
    $replay = "--replay `"$repositoryRoot\tests\data\replay_nv12_64x36_30fps_tone.avi`" --run-seconds"
    # Any other program will do as the version before. This one has a different version, which is what counts.
    $previous = Join-Path $system32 'whoami.exe'
    Copy-Item $previous (Join-Path $folder 'capture_viewer.previous.exe')
    [IO.File]::WriteAllText($state, "trial $Version 1 0`n")
    $process = Start-Process $copy "$replay 8" -Wait -PassThru
    if ($process.ExitCode -ne 0 -or (Test-Path $state)) {
        throw "A new version that runs for 8 seconds did not end its trial (exit code $($process.ExitCode))"
    }
    [IO.File]::WriteAllText($state, "trial $Version 1 1`n")
    $process = Start-Process $copy "$replay 2" -Wait -PassThru
    if ($process.ExitCode -ne 0 -or [IO.File]::ReadAllText($state) -ne "failed $Version 2 0`n" -or
        -not (Test-Path (Join-Path $folder 'capture_viewer.failed.exe')) -or
        (Get-FileHash $copy).Hash -ne (Get-FileHash $previous).Hash) {
        throw "A new version that failed to start twice did not go back (exit code $($process.ExitCode), $([IO.File]::ReadAllText($state)))"
    }
    # Going back starts the earlier version.
    Get-Process capture_viewer -ErrorAction SilentlyContinue | Where-Object Path -eq $copy | Wait-Process -Timeout 60
    Write-Host "Release check passed: $Executable"
}
finally {
    $env:PATH = $savedPath
    Remove-Item Env:SDL_AUDIO_DRIVER -ErrorAction SilentlyContinue
    if (Test-Path $folder) {
        Remove-Item $folder -Recurse -Force
    }
}
