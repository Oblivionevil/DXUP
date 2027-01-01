# Builds DXUP-Setup-<version>.exe: DXUP's DLLs from build_rel (x64) and
# build_rel32 (x86, for 32-bit games), built with ninja beforehand, or here
# with -Native from a Visual Studio developer shell, DXUP Manager and the
# setup (.NET Framework 4.8.1, dotnet SDK). -Upscalers <folder> adds the
# upscalers' runtime DLLs and licenses from the SDK folder (third_party:
# dlss, ffx, xess, streamline) as bin\upscalers, where DXUP's d3d11.dll finds
# them, and names the setup DXUP-Setup-<version>-Upscalers.exe (the manager
# loads them from their makers otherwise). -Beta <n> is for pre-releases: the
# manager knows itself as <version>-beta.<n> (its update notice compares it).
# Without -Upscalers also DXUP-<version>-portable.zip: the DLLs (x64, x86),
# dxup.conf.example and the license.
# -Pgo takes the DLLs from build_pgo64 and build_pgo32 (build_pgo.sh) instead.
param([switch]$Native, [string]$Upscalers = '', [switch]$Pgo, [int]$Beta = 0)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$version = (Select-String -Path (Join-Path $root 'meson.build') -Pattern "version\s*:\s*'([0-9.]+)'").Matches[0].Groups[1].Value

$betaProperty = if ($Beta) { @("-p:DxupBeta=$Beta") } else { @() }
$name = if ($Beta) { "$version-beta.$Beta" } else { $version }

$build64 = if ($Pgo) { 'build_pgo64' } else { 'build_rel' }
$build32 = if ($Pgo) { 'build_pgo32' } else { 'build_rel32' }
if ($Native) { & ninja -C (Join-Path $root $build64); if ($LASTEXITCODE) { throw 'ninja failed' } }
# Direct3D 10/11 and DXGI, and the legacy APIs (deployed to games that use them).
$sources = @{ 'd3d11.dll' = 'd3d11'; 'dxgi.dll' = 'd3d11'; 'ddraw.dll' = 'ddraw'; 'd3d8.dll' = 'd3d8'; 'd3d9.dll' = 'd3d9' }
foreach ($dll in $sources.Keys) {
  foreach ($build in $build64, $build32) {
    if (-not (Test-Path (Join-Path $root "$build\src\$($sources[$dll])\$dll"))) { throw "$dll missing: build $build first" }
  }
}

$package = Join-Path $root 'artifacts\package'
$payload = Join-Path $package 'payload'
if (Test-Path $payload) { Remove-Item -Recurse -Force $payload }
New-Item -ItemType Directory -Force -Path (Join-Path $payload 'bin'), (Join-Path $payload 'bin32') | Out-Null

& dotnet build (Join-Path $root 'manager\DxupManager\DxupManager.csproj') -c Release -nologo -v q "-p:Version=$version" @betaProperty --no-incremental
if ($LASTEXITCODE) { throw 'manager build failed' }
$managerOut = Join-Path $root 'manager\DxupManager\bin\Release\net481'
Copy-Item (Join-Path $managerOut 'DXUP Manager.exe'), (Join-Path $managerOut 'DXUP Manager.exe.config') $payload
foreach ($dll in $sources.Keys) {
  Copy-Item (Join-Path $root "$build64\src\$($sources[$dll])\$dll") (Join-Path $payload 'bin')
  Copy-Item (Join-Path $root "$build32\src\$($sources[$dll])\$dll") (Join-Path $payload 'bin32')
}
Copy-Item (Join-Path $root 'manager\README.txt') $payload
Copy-Item (Join-Path $root 'LICENSE') (Join-Path $payload 'LICENSE.txt')
if ($Upscalers) {
  $target = Join-Path $payload 'bin\upscalers'
  New-Item -ItemType Directory -Force -Path (Join-Path $target 'licenses') | Out-Null
  # (The versions the manager loads too: manager\Shared\UpscalerFiles.cs.)
  foreach ($file in 'dlss_310_9_16\nvngx_dlss.dll', 'dlss_310_9_16\nvngx_dlssg.dll', 'ffx_v240\signedbin\amd_fidelityfx_loader_dx12.dll',
                    'ffx_v240\signedbin\amd_fidelityfx_upscaler_dx12.dll', 'ffx_v240\signedbin\amd_fidelityfx_framegeneration_dx12.dll',
                    'xess\bin\libxess.dll', 'streamline_2_14_16\bin\x64\sl.interposer.dll', 'streamline_2_14_16\bin\x64\sl.common.dll',
                    'streamline_2_14_16\bin\x64\sl.dlss_g.dll', 'streamline_2_14_16\bin\x64\sl.reflex.dll', 'streamline_2_14_16\bin\x64\sl.pcl.dll') {
    Copy-Item (Join-Path $Upscalers $file) $target
  }
  Copy-Item (Join-Path $Upscalers 'dlss\LICENSE.txt') (Join-Path $target 'licenses\NVIDIA-DLSS-LICENSE.txt')
  Copy-Item (Join-Path $Upscalers 'streamline_2_14_16\license.txt') (Join-Path $target 'licenses\NVIDIA-Streamline-LICENSE.txt')
  Copy-Item (Join-Path $Upscalers 'ffx\license.md') (Join-Path $target 'licenses\AMD-FidelityFX-LICENSE.md')
  Copy-Item (Join-Path $Upscalers 'xess\LICENSE.txt') (Join-Path $target 'licenses\Intel-XeSS-LICENSE.txt')
}

& dotnet build (Join-Path $root 'manager\DxupSetup\DxupSetup.csproj') -c Release -nologo -v q "-p:Version=$version" @betaProperty "-p:PayloadDir=$payload" --no-incremental
if ($LASTEXITCODE) { throw 'setup build failed' }
$setup = Join-Path $package ("DXUP-Setup-$name" + $(if ($Upscalers) { '-Upscalers' } else { '' }) + '.exe')
Copy-Item (Join-Path $root 'manager\DxupSetup\bin\Release\net481\DXUP-Setup.exe') $setup -Force
Write-Output "built $setup"

if (-not $Upscalers) {
  $portable = Join-Path $package 'portable_payload'
  if (Test-Path $portable) { Remove-Item -Recurse -Force $portable }
  New-Item -ItemType Directory -Force -Path $portable | Out-Null
  Copy-Item -Recurse (Join-Path $payload 'bin') (Join-Path $portable 'x64')
  Copy-Item -Recurse (Join-Path $payload 'bin32') (Join-Path $portable 'x86')
  Copy-Item (Join-Path $root 'dxup.conf.example'), (Join-Path $payload 'LICENSE.txt') $portable
  $zip = Join-Path $package "DXUP-$name-portable.zip"
  Compress-Archive -Path (Join-Path $portable '*') -DestinationPath $zip -CompressionLevel Optimal -Force
  Write-Output "built $zip"
}
