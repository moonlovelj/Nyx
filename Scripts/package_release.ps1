<#
Package Nyx SceneViewer with prebuilt Bistro assets and emit a ZIP and SHA256.

From the repository root
  .\Scripts\package_release.ps1
  .\Scripts\package_release.ps1 -Version "v2.0.0" -NoTimestamp
  .\Scripts\package_release.ps1 -Version "v2.0.0" -NoTimestamp -KeepStaging

From the Scripts directory
  .\package_release.ps1 -SourceDir "MiniEngine\Build\x64\Release\Output\SceneViewer" -IncludeSymbols
  .\package_release.ps1 -ValidationBuild

Relative -SourceDir and -DistDir paths are resolved from the repository root.
#>

param(
  [string]$SourceDir = "MiniEngine\Build\x64\Release\Output\SceneViewer",
  [string]$DistDir = "dist",
  [string]$PackageName = "Nyx-SceneViewer-win64",
  [string]$Version = "",
  [string]$EnvironmentMap = "a_small_rural_road_4k.dds",
  [string]$VCRedistRoot = "",
  [switch]$IncludeSymbols,
  [switch]$ValidationBuild,
  [switch]$NoTimestamp,
  [switch]$KeepStaging,
  [switch]$AllowDirty
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Resolve-PathFromBase {
  param(
    [Parameter(Mandatory = $true)][string]$Path,
    [Parameter(Mandatory = $true)][string]$Base
  )

  if ([IO.Path]::IsPathRooted($Path)) {
    return [IO.Path]::GetFullPath($Path)
  }
  return [IO.Path]::GetFullPath((Join-Path $Base $Path))
}

function Copy-DirectoryContents {
  param(
    [Parameter(Mandatory = $true)][string]$Source,
    [Parameter(Mandatory = $true)][string]$Destination
  )

  if (-not (Test-Path -LiteralPath $Source -PathType Container)) {
    throw "Required directory not found: $Source"
  }

  New-Item -ItemType Directory -Path $Destination -Force | Out-Null
  Get-ChildItem -LiteralPath $Source -Force |
    Copy-Item -Destination $Destination -Recurse -Force
}

function Resolve-ChildPath {
  param([string]$Root, [string]$RelativePath)
  $rootFull = [IO.Path]::GetFullPath($Root).TrimEnd([char[]]'\/')
  $childFull = [IO.Path]::GetFullPath((Join-Path $rootFull $RelativePath))
  if (-not $childFull.StartsWith($rootFull + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw "Path must remain inside ${rootFull}: $RelativePath"
  }
  return $childFull
}

function Copy-PayloadFile {
  param([string]$Source, [string]$RelativePath)
  if (-not (Test-Path -LiteralPath $Source -PathType Leaf)) {
    throw "Required file not found: $Source"
  }
  $destination = Resolve-ChildPath -Root $payloadRoot -RelativePath $RelativePath
  New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
  Copy-Item -LiteralPath $Source -Destination $destination -Force
}

function Copy-SdkBuildFile {
  param([string]$SdkName, [string]$SdkBin, [string]$RelativePath)
  $builtFile = Join-Path $sourcePath $RelativePath
  $sdkFile = Join-Path $SdkBin $RelativePath
  if ((Get-FileHash -LiteralPath $builtFile -Algorithm SHA256).Hash -ne
      (Get-FileHash -LiteralPath $sdkFile -Algorithm SHA256).Hash) {
    throw "$SdkName output differs from the bundled SDK: $RelativePath. Rebuild SceneViewer."
  }
  Copy-PayloadFile -Source $builtFile -RelativePath $RelativePath
}

function Assert-MiniCache {
  param([string]$Path, [string]$SourceModel)
  $stream = [IO.File]::OpenRead($Path)
  $reader = [IO.BinaryReader]::new($stream)
  try {
    $magic = [Text.Encoding]::ASCII.GetString($reader.ReadBytes(4))
    $version = $reader.ReadUInt32()
    if ($magic -ne "MINI" -or $version -ne $miniVersion) {
      throw "Rebuild the model cache with this release before packaging: $Path"
    }
  } finally {
    $reader.Dispose()
  }
  if ((Get-Item -LiteralPath $Path).LastWriteTimeUtc -lt (Get-Item -LiteralPath $SourceModel).LastWriteTimeUtc) {
    throw "Model cache is older than its source. Load the model before packaging: $Path"
  }
}

function Assert-NyxVtCache {
  param([string]$Path, [string]$SourceModel)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    throw "Required virtual texture cache not found. Load the model before packaging: $Path"
  }
  $stream = [IO.File]::OpenRead($Path)
  $reader = [IO.BinaryReader]::new($stream)
  try {
    if ($stream.Length -lt 80) {
      throw "Virtual texture cache is truncated. Rebuild before packaging: $Path"
    }
    $magicBytes = $reader.ReadBytes(8)
    $expectedMagic = [byte[]](0x4E, 0x59, 0x58, 0x56, 0x54, 0x00, 0x00, 0x00) # "NYXVT\0\0\0"
    $magicMatches = $magicBytes.Length -eq $expectedMagic.Length
    for ($i = 0; $magicMatches -and $i -lt $expectedMagic.Length; $i++) {
      if ($magicBytes[$i] -ne $expectedMagic[$i]) { $magicMatches = $false }
    }
    $version = $reader.ReadUInt32()
    $headerSize = $reader.ReadUInt32()
    if (-not $magicMatches -or $version -ne $nyxVtVersion -or $headerSize -ne 80) {
      throw "Rebuild the virtual texture cache with this release before packaging: $Path"
    }
  } finally {
    $reader.Dispose()
  }
  if ((Get-Item -LiteralPath $Path).LastWriteTimeUtc -lt (Get-Item -LiteralPath $SourceModel).LastWriteTimeUtc) {
    throw "Virtual texture cache is older than its source. Load the model before packaging: $Path"
  }
}

function Assert-DdsTexture {
  param([string]$Path)
  $stream = [IO.File]::OpenRead($Path)
  $reader = [IO.BinaryReader]::new($stream)
  try {
    if ([Text.Encoding]::ASCII.GetString($reader.ReadBytes(4)) -ne "DDS ") {
      throw "Expected a compiled DDS texture, not a source or LFS pointer: $Path"
    }
  } finally {
    $reader.Dispose()
  }
}

$repoRoot = Split-Path -Parent $PSScriptRoot
$sourcePath = Resolve-PathFromBase -Path $SourceDir -Base $repoRoot
$distPath = Resolve-PathFromBase -Path $DistDir -Base $repoRoot

if ($PackageName -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$') {
  throw "PackageName must be a simple file name without directory components."
}
$miniVersionMatch = [regex]::Match((Get-Content -LiteralPath (Join-Path $repoRoot "MiniEngine\Model\Scene\ModelLoader.h") -Raw), '#define\s+CURRENT_MINI_FILE_VERSION\s+(\d+)')
if (-not $miniVersionMatch.Success) { throw "Could not determine the model cache version." }
$miniVersion = [uint32]$miniVersionMatch.Groups[1].Value
$nyxVtVersionMatch = [regex]::Match((Get-Content -LiteralPath (Join-Path $repoRoot "MiniEngine\Core\RHI\NyxVtContainer.h") -Raw), 'kNyxVtVersion\s*=\s*(\d+)u?')
if (-not $nyxVtVersionMatch.Success) { throw "Could not determine the virtual texture cache version." }
$nyxVtVersion = [uint32]$nyxVtVersionMatch.Groups[1].Value
$sourceCommit = (& git -C $repoRoot rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) { throw "Could not determine the source commit." }
$sourceChanges = @(& git -C $repoRoot diff HEAD --name-only --ignore-submodules=untracked -- MiniEngine)
if ($LASTEXITCODE -ne 0) { throw "Could not check renderer source changes." }
if ($sourceChanges.Count -ne 0 -and -not $ValidationBuild -and -not $AllowDirty) {
  throw "Commit renderer source changes before packaging a release."
}
if ($ValidationBuild) {
  $validationChanges = @(& git -C $repoRoot status --porcelain --untracked-files=normal --ignore-submodules=none -- MiniEngine)
  if ($LASTEXITCODE -ne 0) { throw "Could not check the validation build source tree." }
  $validationSourceState = if ($validationChanges.Count) { 'local changes' } else { 'clean' }
}

if (-not (Test-Path -LiteralPath $sourcePath)) {
  throw "SourceDir not found: $sourcePath"
}

$exePath = Join-Path $sourcePath "SceneViewer.exe"
if (-not (Test-Path -LiteralPath $exePath)) {
  throw "SceneViewer.exe not found under SourceDir: $sourcePath"
}

# Use the build's feature setting, not a possibly stale DLL left in SourceDir.
$dlssBuildPath = Join-Path $sourcePath "NyxDlssBuild.txt"
if (-not (Test-Path -LiteralPath $dlssBuildPath -PathType Leaf)) {
  throw "NyxDlssBuild.txt is missing. Rebuild SceneViewer before packaging."
}
$dlssBuild = Get-Content -LiteralPath $dlssBuildPath -Raw | ConvertFrom-StringData
if ($dlssBuild.Enabled -notin @('true', 'false') -or $dlssBuild.Configuration -ne 'Release' -or $dlssBuild.Platform -ne 'x64') {
  throw "SourceDir must contain a Release x64 build with valid DLSS build metadata."
}
$includeDlss = $dlssBuild.Enabled -eq 'true'
if ($includeDlss) {
  $dlssDll = Join-Path $sourcePath 'nvngx_dlss.dll'
  if (-not (Test-Path -LiteralPath $dlssDll -PathType Leaf)) {
    throw "DLSS-enabled release is missing nvngx_dlss.dll. Rebuild with the pinned SDK submodule."
  }
  $productionDll = Join-Path $repoRoot 'MiniEngine\ThirdParty\DLSS\lib\Windows_x86_64\rel\nvngx_dlss.dll'
  if ((Get-FileHash -LiteralPath $dlssDll -Algorithm SHA256).Hash -ne
      (Get-FileHash -LiteralPath $productionDll -Algorithm SHA256).Hash) {
    throw "DLSS runtime differs from the pinned submodule's production DLL. Rebuild SceneViewer."
  }
}

$slangRoot = Join-Path $repoRoot 'MiniEngine\ThirdParty\Slang'
$slangBin = Join-Path $slangRoot 'bin'
$slangSdk = ([xml](Get-Content -LiteralPath (Join-Path $slangRoot 'NyxSlangSdk.props') -Raw)).Project.PropertyGroup
$slangBuildPath = Join-Path $sourcePath 'NyxSlangBuild.txt'
if (-not (Test-Path -LiteralPath $slangBuildPath -PathType Leaf)) {
  throw "NyxSlangBuild.txt is missing. Rebuild SceneViewer before packaging."
}
$slangBuild = Get-Content -LiteralPath $slangBuildPath -Raw | ConvertFrom-StringData
$slangModule = $slangBuild['ModuleDirectory']
if ($slangBuild['Version'] -ne $slangSdk.NyxSlangVersion -or
    $slangBuild['Sha256'] -notmatch '^[0-9a-fA-F]{64}$' -or $slangBuild['Sha256'] -ne $slangSdk.NyxSlangSha256 -or
    $slangModule -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$' -or $slangModule -ne $slangSdk.NyxSlangModuleDirectory) {
  throw "SourceDir Slang build metadata differs from the bundled SDK. Rebuild SceneViewer before packaging."
}

$dxcRoot = Join-Path $repoRoot 'MiniEngine\ThirdParty\DXC'
$dxcBin = Join-Path $dxcRoot 'bin\x64'
$dxcSdk = ([xml](Get-Content -LiteralPath (Join-Path $dxcRoot 'NyxDxcSdk.props') -Raw)).Project.PropertyGroup
$dxcBuildPath = Join-Path $sourcePath 'NyxDxcBuild.txt'
if (-not (Test-Path -LiteralPath $dxcBuildPath -PathType Leaf)) {
  throw "NyxDxcBuild.txt is missing. Rebuild SceneViewer before packaging."
}
$dxcBuild = Get-Content -LiteralPath $dxcBuildPath -Raw | ConvertFrom-StringData
if ([string]::IsNullOrWhiteSpace($dxcBuild['Tag']) -or $dxcBuild['Tag'] -cne $dxcSdk.NyxDxcTag -or
    $dxcBuild['Channel'] -notin @('release', 'preview') -or $dxcBuild['Channel'] -ne $dxcSdk.NyxDxcChannel -or
    $dxcBuild['Sha256'] -notmatch '^[0-9a-fA-F]{64}$' -or $dxcBuild['Sha256'] -ne $dxcSdk.NyxDxcSha256) {
  throw "SourceDir DXC build metadata differs from the bundled SDK. Rebuild SceneViewer before packaging."
}

$timestamp = Get-Date -Format "yyyyMMdd-HHmmss"
$nameParts = @($PackageName)
if (-not [string]::IsNullOrWhiteSpace($Version)) {
  if ($Version -notmatch '^v\d+\.\d+\.\d+([\-+][0-9A-Za-z\.-]+)?$') {
    throw "Invalid Version format: '$Version'. Expected like v1.0.0 or v1.0.0-beta.1"
  }
  $nameParts += $Version
}
if ($ValidationBuild) {
  $nameParts += 'validation'
}
if (-not $NoTimestamp) {
  $nameParts += $timestamp
}
$packageStem = ($nameParts -join "-")
$zipPath = Resolve-ChildPath -Root $distPath -RelativePath "$packageStem.zip"
$shaPath = "$zipPath.sha256"
$stagingRoot = Resolve-ChildPath -Root $distPath -RelativePath "_staging_$packageStem"
$payloadRoot = Resolve-ChildPath -Root $stagingRoot -RelativePath $packageStem

New-Item -ItemType Directory -Path $distPath -Force | Out-Null

if (Test-Path -LiteralPath $stagingRoot) {
  Remove-Item -LiteralPath $stagingRoot -Recurse -Force
}
New-Item -ItemType Directory -Path $payloadRoot -Force | Out-Null

Write-Host "Collecting release runtime from: $sourcePath"
$runtimeFiles = @("SceneViewer.exe", "WinPixEventRuntime.dll")
foreach ($runtimeFile in $runtimeFiles) {
  Copy-PayloadFile -Source (Join-Path $sourcePath $runtimeFile) -RelativePath $runtimeFile
}
Copy-PayloadFile -Source $dlssBuildPath -RelativePath 'NyxDlssBuild.txt'
if ($includeDlss) {
  Copy-PayloadFile -Source $dlssDll -RelativePath 'nvngx_dlss.dll'
  Copy-PayloadFile -Source (Join-Path $repoRoot 'MiniEngine\ThirdParty\DLSS\LICENSE.txt') -RelativePath 'MiniEngine\ThirdParty\DLSS\LICENSE.txt'
}
Copy-PayloadFile -Source (Join-Path $sourcePath "D3D12\D3D12Core.dll") -RelativePath "D3D12\D3D12Core.dll"
if (Test-Path -LiteralPath (Join-Path $sourcePath "SceneViewer.exe.manifest")) {
  Copy-PayloadFile -Source (Join-Path $sourcePath "SceneViewer.exe.manifest") -RelativePath "SceneViewer.exe.manifest"
}
Copy-PayloadFile -Source $dxcBuildPath -RelativePath 'NyxDxcBuild.txt'
foreach ($dll in @('dxcompiler.dll', 'dxil.dll')) {
  Copy-SdkBuildFile -SdkName DXC -SdkBin $dxcBin -RelativePath $dll
}
Copy-PayloadFile -Source $slangBuildPath -RelativePath 'NyxSlangBuild.txt'
foreach ($dll in @('slang.dll', 'slang-compiler.dll', 'slang-rt.dll')) {
  Copy-SdkBuildFile -SdkName Slang -SdkBin $slangBin -RelativePath $dll
}
$slangModuleFiles = @(Get-ChildItem -LiteralPath (Join-Path $slangBin $slangModule) -Recurse -File)
if ($slangModuleFiles.Count -eq 0) { throw "Slang SDK module directory is empty: $slangModule" }
foreach ($moduleFile in $slangModuleFiles) {
  Copy-SdkBuildFile -SdkName Slang -SdkBin $slangBin -RelativePath $moduleFile.FullName.Substring($slangBin.Length + 1)
}

# Use the compiler's redistributable directories, never arbitrary system DLLs.
if ([string]::IsNullOrWhiteSpace($VCRedistRoot)) {
  $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
  if (-not (Test-Path -LiteralPath $vswhere)) { throw "Specify -VCRedistRoot pointing to the MSVC redistributable x64 directory." }
  $vsInstall = (& $vswhere -latest -version '[17.0,18.0)' -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
  if ([string]::IsNullOrWhiteSpace($vsInstall)) { throw "Visual C++ redistributable directory was not found." }
  $redistVersion = Get-ChildItem -LiteralPath (Join-Path $vsInstall "VC\Redist\MSVC") -Directory |
    Where-Object { $_.Name -match '^\d+\.\d+\.\d+$' } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
  if ($null -eq $redistVersion) { throw "Visual C++ redistributable version was not found." }
  $VCRedistRoot = Join-Path $redistVersion.FullName "x64"
}
foreach ($runtimeName in @("concrt140.dll", "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "msvcp140_atomic_wait.dll", "msvcp140_codecvt_ids.dll", "vcruntime140.dll", "vcruntime140_1.dll")) {
  Copy-PayloadFile -Source (Join-Path $VCRedistRoot "Microsoft.VC143.CRT\$runtimeName") -RelativePath $runtimeName
}
Copy-PayloadFile -Source (Join-Path $VCRedistRoot "Microsoft.VC143.OpenMP\vcomp140.dll") -RelativePath "vcomp140.dll"
if ($IncludeSymbols) {
  Copy-PayloadFile -Source (Join-Path $sourcePath "SceneViewer.pdb") -RelativePath "SceneViewer.pdb"
}

# Runtime Slang compilation needs source files and their original relative include layout.
$shaderTrees = @(
  @{
    Source = Join-Path $repoRoot "MiniEngine\Model\Shaders"
    Destination = Join-Path $payloadRoot "MiniEngine\Model\Shaders"
  },
  @{
    Source = Join-Path $repoRoot "MiniEngine\Core\Shaders"
    Destination = Join-Path $payloadRoot "MiniEngine\Core\Shaders"
  }
)

foreach ($shaderTree in $shaderTrees) {
  Write-Host "Including shader tree: $($shaderTree.Source)"
  Copy-DirectoryContents -Source $shaderTree.Source -Destination $shaderTree.Destination
}

$modelShaderHeaders = @(
  "AttributeCodec.h",
  "Compressed1Codec.h",
  "StructsIO.h",
  "MeshletStructs.h",
  "GeometryStreamingShared.h",
  "MaterialBindingShared.h",
  "VirtualShadowMapShared.h",
  "VirtualShadowMapCullShared.h"
)
$modelPackageRoot = Join-Path $payloadRoot "MiniEngine\Model\Shared"
New-Item -ItemType Directory -Path $modelPackageRoot -Force | Out-Null
foreach ($headerName in $modelShaderHeaders) {
  $headerSource = Join-Path (Join-Path $repoRoot "MiniEngine\Model\Shared") $headerName
  if (-not (Test-Path -LiteralPath $headerSource -PathType Leaf)) {
    throw "Required shader header not found: $headerSource"
  }
  Copy-Item -LiteralPath $headerSource -Destination (Join-Path $modelPackageRoot $headerName) -Force
}

# One precompiled environment preserves the default lighting without source HDRs.
$hdriSourceRoot = Join-Path $repoRoot "MiniEngine\SceneViewer\Textures\HDRIs"
$hdriDestRoot = Join-Path $payloadRoot "Textures\HDRIs"
$environmentSource = Resolve-ChildPath -Root $hdriSourceRoot -RelativePath $EnvironmentMap
Assert-DdsTexture -Path $environmentSource
Copy-PayloadFile -Source $environmentSource -RelativePath ("Textures\HDRIs\" + [IO.Path]::GetFileName($EnvironmentMap))

# Keep the tiny default scene and a complete, precompiled Bistro runtime.
$assetSourceRoot = Join-Path $repoRoot "MiniEngine\SceneViewer\Assets"
foreach ($sampleName in @("bunny", "bistro-metalrough")) {
  $sampleRoot = Join-Path $assetSourceRoot $sampleName
  $modelName = if ($sampleName -eq "bunny") { "bunny" } else { "bistro_metalrough" }
  $modelSource = Join-Path $sampleRoot "$modelName.gltf"
  $cacheSource = Join-Path $sampleRoot "$modelName.mini"
  Assert-MiniCache -Path $cacheSource -SourceModel $modelSource
  foreach ($fileName in @("$modelName.gltf", "$modelName.mini")) {
    Copy-PayloadFile -Source (Join-Path $sampleRoot $fileName) -RelativePath "Assets\$sampleName\$fileName"
  }
  $gltf = Get-Content -LiteralPath $modelSource -Raw | ConvertFrom-Json
  foreach ($buffer in $gltf.buffers) {
    $bufferPath = [Uri]::UnescapeDataString([string]$buffer.uri)
    Copy-PayloadFile -Source (Resolve-ChildPath -Root $sampleRoot -RelativePath $bufferPath) -RelativePath "Assets\$sampleName\$bufferPath"
  }
  $imagesProperty = $gltf.PSObject.Properties['images']
  if ($null -ne $imagesProperty -and @($gltf.images).Count -gt 0) {
    $vtCacheSource = Join-Path $sampleRoot "$modelName.nyxvt"
    Assert-NyxVtCache -Path $vtCacheSource -SourceModel $modelSource
    Copy-PayloadFile -Source $vtCacheSource -RelativePath "Assets\$sampleName\$modelName.nyxvt"
  }
  Write-Host "Included prebuilt scene: $sampleName"
}

# Preserve notice paths, including the files referenced by THIRD_PARTY_NOTICES.md.
$extraFiles = @(
  "LICENSE", "THIRD_PARTY_NOTICES.md", "MiniEngine/License.txt",
  "MiniEngine/ThirdParty/imgui/LICENSE.txt", "MiniEngine/ThirdParty/imgui/imstb_rectpack.h",
  "MiniEngine/ThirdParty/imgui/imstb_textedit.h", "MiniEngine/ThirdParty/imgui/imstb_truetype.h",
  "MiniEngine/ThirdParty/meshoptimizer/LICENSE.md", "MiniEngine/ThirdParty/lz4/LICENSE",
  "MiniEngine/ThirdParty/cgltf/LICENSE", "MiniEngine/ThirdParty/nlohmann/json.hpp",
  "MiniEngine/ThirdParty/Slang/LICENSE",
  "MiniEngine/ThirdParty/DXC/LICENSE-MIT.txt",
  "MiniEngine/ThirdParty/DXC/LICENSE-LLVM.txt",
  "MiniEngine/ThirdParty/DXC/LICENSE-MS.txt",
  "MiniEngine/ThirdParty/D3D12MA/LICENSE.txt",
  "MiniEngine/Core/PostProcess/XeGTAO.cpp", "MiniEngine/SceneViewer/Assets/bistro-metalrough/LICENSE"
)
foreach ($name in $extraFiles) {
  Copy-PayloadFile -Source (Join-Path $repoRoot $name) -RelativePath $name
}
foreach ($sdkRoot in @($slangRoot, $dxcRoot)) {
  $notices = Get-ChildItem -LiteralPath $sdkRoot -Force | Where-Object {
    $_.Name -match '^(?:licen[cs]es?|copying|notices?|third[-_]party[-_]notices?)(?:[._-][^/]*)?$'
  }
  foreach ($notice in $notices) {
    $relative = $notice.FullName.Substring($repoRoot.Length + 1).Replace('\', '/')
    if ($relative -in $extraFiles) { continue }
    if ($notice.PSIsContainer) {
      Copy-DirectoryContents -Source $notice.FullName -Destination (Join-Path $payloadRoot $relative)
    } else {
      Copy-PayloadFile -Source $notice.FullName -RelativePath $relative
    }
  }
}
Copy-PayloadFile -Source (Join-Path $assetSourceRoot "bistro-metalrough\LICENSE") -RelativePath "Assets\bistro-metalrough\LICENSE"
foreach ($dependencyName in @("directxmesh_desktop_win10.2024.10.29.1", "directxtex_desktop_win10.2024.10.29.1", "Microsoft.Direct3D.D3D12.1.621.0", "WinPixEventRuntime.1.0.240308001", "zlib-msvc-x64.1.2.11.8900")) {
  $dependencyRoot = Join-Path $repoRoot "Packages\$dependencyName"
  $notices = @(Get-ChildItem -LiteralPath $dependencyRoot -Recurse -File | Where-Object { $_.Name -match '(?i)^(license|notice|copying|copyright)' -or $_.Name -eq 'zlib.h' })
  foreach ($notice in $notices) {
    Copy-PayloadFile -Source $notice.FullName -RelativePath $notice.FullName.Substring($repoRoot.Length + 1)
  }
}

$launcher = @'
@echo off
setlocal
pushd "%~dp0"
SceneViewer.exe -model "Assets\bistro-metalrough\bistro_metalrough.gltf" %*
set "result=%errorlevel%"
popd
exit /b %result%
'@
[IO.File]::WriteAllText((Join-Path $payloadRoot "LaunchBistro.cmd"), ($launcher -replace "\r?\n", "`r`n") + "`r`n", [Text.Encoding]::ASCII)
$readme = @"
Nyx $Version - Virtualized Geometry, Virtual Texturing & VSM Demo

Quick start
  Extract the entire ZIP to a writable directory and run LaunchBistro.cmd.
  Running SceneViewer.exe directly opens the default bunny scene.

Requirements
  Windows 10/11 x64; a current graphics driver; DirectX 12 mesh shaders,
  Shader Model 6.6, and 64-bit integer atomics on typed textures.
  Optional hardware virtual texturing: D3D12 Tiled Resources Tier 2 and
  Sampler Feedback Tier 0.9 (falls back to resident textures otherwise).

Included
  Bistro with prebuilt geometry, virtual texture (.nyxvt) BC7 cache, and animations.
  The default bunny scene and one precompiled environment map.
  Slang/DXC, D3D12 Agility, Visual C++ and OpenMP runtime dependencies.
  Shaders compile at startup; scene geometry and textures are already compiled.

Controls
  W/A/S/D and Q/E: move; mouse: look; mouse wheel: movement speed.
  Shift: toggle fine movement. Backspace: show/hide tuning UI.
  Hold Alt to interact with the UI.
  Camera/Lock Camera: lock/unlock the current view.
  Application/Pause Animations: pause/resume all model animations.
  Application/GLTF: switch included scenes; Application/IBL: environment.

Display Resolution defaults to Monitor Native. Change it under Graphics/Display.
Graphics/HDR selects tone mapping (default: GT7) and exposure settings.
Graphics/AA selects AA and diagnostic views. Default: DLSS Quality, with TAA fallback.
DLAA/DLSS require a compatible NVIDIA RTX GPU and driver.
DLSS derives render size; other modes render at display size. Disable diagnostics when profiling.

Source and documentation: https://github.com/moonlovelj/Nyx
Bistro source: https://github.com/moonlovelj/bistro-metalrough
Source commit: $sourceCommit
See LICENSE, THIRD_PARTY_NOTICES.md, and the included component licenses.
"@
[IO.File]::WriteAllText((Join-Path $payloadRoot "README.txt"), $readme, [Text.Encoding]::ASCII)
$bistroCommit = (& git -C (Join-Path $assetSourceRoot "bistro-metalrough") rev-parse HEAD).Trim()
$exeHash = (Get-FileHash -LiteralPath $exePath -Algorithm SHA256).Hash.ToLowerInvariant()
$buildInfo = "Version: $Version`r`nSource commit: $sourceCommit`r`nBistro commit: $bistroCommit`r`nConfiguration: Release x64`r`nMINI cache version: $miniVersion`r`nNYXVT cache version: $nyxVtVersion`r`nSceneViewer.exe SHA256: $exeHash`r`n"
$buildInfo += "DLSS enabled: $($dlssBuild.Enabled)`r`n"
$buildInfo += "DXC tag: $($dxcBuild.Tag)`r`nDXC channel: $($dxcBuild.Channel)`r`nDXC archive SHA256: $($dxcBuild.Sha256)`r`n"
$buildInfo += "Slang version: $($slangBuild.Version)`r`nSlang release archive SHA256: $($slangBuild.Sha256)`r`n"
if ($ValidationBuild) {
  $buildInfo += "Package type: local validation`r`nMiniEngine source tree: $validationSourceState`r`n"
}
[IO.File]::WriteAllText((Join-Path $payloadRoot "BUILDINFO.txt"), $buildInfo, [Text.Encoding]::ASCII)

$requiredPackagePaths = @(
  "SceneViewer.exe",
  "NyxDlssBuild.txt",
  "NyxSlangBuild.txt",
  "NyxDxcBuild.txt",
  "slang.dll",
  "slang-compiler.dll",
  "slang-rt.dll",
  $slangModule,
  "dxcompiler.dll",
  "dxil.dll",
  "D3D12\D3D12Core.dll",
  "vcruntime140.dll",
  "msvcp140.dll",
  "vcomp140.dll",
  "LaunchBistro.cmd",
  "README.txt",
  "MiniEngine\Model\Shaders\VirtualGeometry\VBufferMesh.slang",
  "MiniEngine\Model\Shared\AttributeCodec.h",
  "MiniEngine\Model\Shared\Compressed1Codec.h",
  "MiniEngine\Model\Shared\StructsIO.h",
  "MiniEngine\Model\Shared\MeshletStructs.h",
  "MiniEngine\Model\Shared\GeometryStreamingShared.h",
  "MiniEngine\Model\Shared\MaterialBindingShared.h",
  "MiniEngine\Model\Shared\VirtualShadowMapShared.h",
  "MiniEngine\Model\Shared\VirtualShadowMapCullShared.h",
  "MiniEngine\Core\Shaders\Math.hlsli",
  "Textures\HDRIs",
  "Assets\bunny\bunny.mini",
  "Assets\bistro-metalrough\bistro_metalrough.gltf",
  "Assets\bistro-metalrough\bistro_metalrough.mini",
  "Assets\bistro-metalrough\bistro_metalrough.nyxvt",
  "Assets\bistro-metalrough\bistro-anim.bin",
  "Assets\bistro-metalrough\LICENSE"
)
if ($includeDlss) {
  $requiredPackagePaths += @('nvngx_dlss.dll', 'MiniEngine\ThirdParty\DLSS\LICENSE.txt')
}

foreach ($relativePath in $requiredPackagePaths) {
  $requiredPath = Join-Path $payloadRoot $relativePath
  if (-not (Test-Path -LiteralPath $requiredPath)) {
    throw "Required package content missing: $relativePath"
  }
}

if (-not $IncludeSymbols) {
  $symbolPatterns = @("*.pdb", "*.ipdb", "*.iobj", "*.ilk")
  foreach ($pattern in $symbolPatterns) {
    Get-ChildItem -LiteralPath $payloadRoot -Recurse -File -Filter $pattern -ErrorAction SilentlyContinue |
      Remove-Item -Force
  }
}

if (Test-Path -LiteralPath $zipPath) {
  Remove-Item -LiteralPath $zipPath -Force
}
if (Test-Path -LiteralPath $shaPath) {
  Remove-Item -LiteralPath $shaPath -Force
}

Write-Host "Creating package: $zipPath"
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($payloadRoot, $zipPath, [IO.Compression.CompressionLevel]::Optimal, $true)
if ((Get-Item -LiteralPath $zipPath).Length -ge 2GB) {
  throw "Package exceeds the GitHub Release per-file limit. Split the scene assets before publishing."
}

$sha256 = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
$shaLine = "$sha256 *$([IO.Path]::GetFileName($zipPath))"
Set-Content -LiteralPath $shaPath -Value $shaLine -Encoding ascii

if (-not $KeepStaging) {
  Remove-Item -LiteralPath $stagingRoot -Recurse -Force
}

Write-Host ""
Write-Host "Done."
Write-Host "ZIP:      $zipPath"
Write-Host "SHA256:   $sha256"
Write-Host "SHA file: $shaPath"
