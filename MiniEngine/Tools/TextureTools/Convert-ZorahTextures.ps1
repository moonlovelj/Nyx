<#
.SYNOPSIS
Convert the Zorah BCn/Zstd KTX2 texture set and write a Nyx-specific DDS glTF.
.EXAMPLE
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Convert-ZorahTextures.ps1 -DryRun
.EXAMPLE
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Convert-ZorahTextures.ps1 -DownloadKtx -Sample
.EXAMPLE
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Convert-ZorahTextures.ps1 -DownloadKtx
#>
[CmdletBinding()]
param(
    [string]$AssetDirectory,
    [string]$Gltf,
    [string]$OutputDirectory = 'textures_dds',
    [string]$OutputGltf,
    [string]$KtxExe,
    [string]$TexconvExe,
    [switch]$DownloadKtx,
    [switch]$DryRun,
    [switch]$Sample,
    [switch]$Force,
    [switch]$Cpu
)

$ErrorActionPreference = 'Stop'
if ($DryRun -and $Sample) { throw '-DryRun and -Sample cannot be combined.' }
# Windows PowerShell 5.1 can evaluate parameter defaults before PSScriptRoot is set.
if (-not $TexconvExe) {
    $TexconvExe = Join-Path $PSScriptRoot 'texconv.exe'
}
if (-not $AssetDirectory) {
    $AssetDirectory = Join-Path $PSScriptRoot '..\..\SceneViewer\Assets\zorah_textured_public.v1'
}

$pythonCommand = Get-Command python -ErrorAction SilentlyContinue
$pythonPrefix = @()
if (-not $pythonCommand) {
    $pythonCommand = Get-Command py -ErrorAction SilentlyContinue
    $pythonPrefix = @('-3')
}
if (-not $pythonCommand) { throw 'Python 3.11 or newer is required.' }
& $pythonCommand.Source @pythonPrefix -c 'import sys; sys.exit(0 if sys.version_info >= (3, 11) else 1)'
if ($LASTEXITCODE -ne 0) { throw 'Python 3.11 or newer is required.' }

if ($DownloadKtx -and -not $DryRun -and -not $KtxExe) {
    # Official Khronos release. The SHA256 is published on the release assets page.
    # Extract with 7-Zip; never execute the installer or modify system registration.
    $version = '4.4.2'
    $expectedHash = '1F323B0FEC19794F5E6C0425A61D4B1DA396872A10BE862D105F4F4B2D2957FE'
    $toolRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '.tools'))
    $ktxRoot = [IO.Path]::GetFullPath((Join-Path $toolRoot "ktx-$version"))
    $KtxExe = Join-Path $ktxRoot 'bin\ktx.exe'
    if (-not (Test-Path -LiteralPath $KtxExe)) {
        $sevenCommand = Get-Command 7z -ErrorAction SilentlyContinue
        $sevenZip = if ($sevenCommand) { $sevenCommand.Source } else { $null }
        foreach ($candidate in @("$env:ProgramFiles\7-Zip\7z.exe", "${env:ProgramFiles(x86)}\7-Zip\7z.exe")) {
            if (-not $sevenZip -and (Test-Path -LiteralPath $candidate)) { $sevenZip = $candidate }
        }
        if (-not $sevenZip) {
            throw 'Portable setup needs 7-Zip. Alternatively install KTX-Software from https://github.com/KhronosGroup/KTX-Software/releases/tag/v4.4.2 and pass -KtxExe.'
        }
        $downloadRoot = Join-Path $toolRoot 'downloads'
        New-Item -ItemType Directory -Force -Path $downloadRoot | Out-Null
        $packageName = "KTX-Software-$version-Windows-x64.exe"
        $package = Join-Path $downloadRoot $packageName
        $url = "https://github.com/KhronosGroup/KTX-Software/releases/download/v$version/$packageName"
        if (-not (Test-Path -LiteralPath $package)) {
            Write-Host "Downloading official Khronos KTX-Software $version..."
            Invoke-WebRequest -Uri $url -OutFile $package -UseBasicParsing
        }
        $actualHash = (Get-FileHash -LiteralPath $package -Algorithm SHA256).Hash
        if ($actualHash -ne $expectedHash) { throw "SHA256 mismatch; refusing to extract $package" }
        & $sevenZip x $package ('-o' + $ktxRoot) 'bin\*' '*LICENSE*' '-y' '-bso0' '-bsp0'
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $KtxExe)) { throw 'KTX tool extraction failed.' }
    }
}

$arguments = @((Join-Path $PSScriptRoot 'convert_zorah_textures.py'), '--asset-dir', $AssetDirectory,
               '--output-dir', $OutputDirectory, '--texconv', $TexconvExe)
if ($Gltf) { $arguments += @('--gltf', $Gltf) }
if ($OutputGltf) { $arguments += @('--output-gltf', $OutputGltf) }
if ($KtxExe) { $arguments += @('--ktx', $KtxExe) }
if ($DryRun) { $arguments += '--dry-run' }
if ($Sample) { $arguments += '--sample' }
if ($Force) { $arguments += '--force' }
if ($Cpu) { $arguments += '--cpu' }

& $pythonCommand.Source @pythonPrefix @arguments
if ($LASTEXITCODE -ne 0) { throw "Zorah texture conversion failed (exit $LASTEXITCODE). See the message above and textures_dds/conversion.log." }
