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

    # The launcher and the PDB that reads crash dumps are outside the app's folder. That folder is flat, because an update unpacks it without folders.
    $appFolder = Join-Path $folder 'current'
    $rootNames = (Get-ChildItem $folder | Sort-Object Name).Name -join ', '
    if ($rootNames -ne 'capture_viewer.exe, current, symbols') {
        throw "Expected capture_viewer.exe, current and symbols at the root, found: $rootNames"
    }
    foreach ($name in 'capture_viewer.exe', 'quirks.json', 'LICENSE',
        'THIRD_PARTY_NOTICES.txt', 'license_cimgui.txt', 'license_cjson.txt', 'license_ffmpeg.txt',
        'license_fsr1.txt', 'license_imgui.txt', 'license_sdl3.txt') {
        if (-not (Test-Path (Join-Path $appFolder $name))) {
            throw "$name is missing from the package"
        }
    }
    if (Get-ChildItem $appFolder -Directory) {
        throw 'The current folder has a subfolder, which an update would flatten'
    }
    # The same command as install_unpack in install.c.
    $updateFolder = New-Item -ItemType Directory (Join-Path $extractFolder 'update')
    Copy-Item $Package (Join-Path $updateFolder 'package.zip')
    Push-Location $updateFolder
    & "$env:SystemRoot\System32\tar.exe" -xf package.zip --strip-components 2 '*/current/*'
    $tarExitCode = $LASTEXITCODE
    Pop-Location
    Remove-Item (Join-Path $updateFolder 'package.zip')
    $expectedHashes = Get-ChildItem $appFolder | Sort-Object Name | ForEach-Object { "$($_.Name) $((Get-FileHash $_.FullName).Hash)" }
    $updateHashes = Get-ChildItem $updateFolder | Sort-Object Name | ForEach-Object { "$($_.Name) $((Get-FileHash $_.FullName).Hash)" }
    if ($tarExitCode -ne 0 -or ($expectedHashes -join "`n") -ne ($updateHashes -join "`n")) {
        throw 'An update would not unpack the same app files as the zip holds'
    }

    $symbolNames = (Get-ChildItem (Join-Path $folder 'symbols')).Name -join ', '
    if ($symbolNames -ne 'capture_viewer.pdb') {
        throw "Expected only capture_viewer.pdb in symbols, found: $symbolNames"
    }

    if (Get-ChildItem $folder -Recurse -Filter *.dll) {
        throw 'The package contains a DLL, but the app is built as one executable'
    }
    Get-ChildItem $folder -File -Recurse | Format-Table Name, Length | Out-String | Write-Host

    $executable = Join-Path $folder 'capture_viewer.exe'
    foreach ($path in $executable, (Join-Path $appFolder 'capture_viewer.exe')) {
        $productVersion = (Get-Item $path).VersionInfo.ProductVersion
        if ($productVersion -ne $Version) {
            throw "$path has version '$productVersion', expected '$Version'"
        }
    }

    # A build machine has the Visual C++ runtime in System32, so finding a DLL there proves nothing for it.
    $system32 = Join-Path $env:SystemRoot 'System32'
    foreach ($binary in Get-ChildItem $folder -File -Recurse | Where-Object Extension -in '.exe', '.dll') {
        $imports = & $dumpbin /nologo /dependents $binary.FullName |
            ForEach-Object { if ($_ -match '^\s+(\S+\.dll)\s*$') { $Matches[1] } }
        if ($LASTEXITCODE -ne 0) {
            throw "dumpbin failed on $($binary.Name)"
        }
        foreach ($import in $imports) {
            $isInPackage = Test-Path (Join-Path $binary.DirectoryName $import)
            $isPartOfWindows = $import -match '^(api|ext)-ms-' -or ((Test-Path (Join-Path $system32 $import)) -and
                $import -notmatch '^(vcruntime|msvcp|concrt|vccorlib|vcomp)')
            if (-not ($isInPackage -or $isPartOfWindows)) {
                throw "$($binary.Name) needs $import, which is neither in the package nor part of Windows"
            }
        }
    }

    # Through the launcher, so this also checks that it finds the app and passes on arguments, output and exit code.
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
