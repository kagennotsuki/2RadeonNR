# Build the Vulkan-only 2RadeonNR worker with the baseline D3D12 compute and UI code.
param(
    [string]$Out = (Join-Path $PSScriptRoot '..\out\vulkan-worker'),
    [string]$VulkanInclude = $(if ($env:VULKAN_SDK) { Join-Path $env:VULKAN_SDK 'Include' })
)
$ErrorActionPreference = 'Stop'
$repo = Resolve-Path (Join-Path $PSScriptRoot '..')
$src  = Join-Path $repo 'src'
$imgui = Join-Path $repo 'third_party\imgui-1.90.9'
$minhook = Join-Path $repo 'third_party\minhook'
$pluginSdk = Join-Path $repo 'third_party\optiscaler-plugin-sdk'
if (-not $VulkanInclude -or -not (Test-Path -LiteralPath (Join-Path $VulkanInclude 'vulkan\vulkan.h'))) {
    throw 'Pass -VulkanInclude pointing to Vulkan-Headers/include, or set VULKAN_SDK.'
}
$VulkanInclude = (Resolve-Path -LiteralPath $VulkanInclude).Path

$vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $vcvars)) {
    $vcvars = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
}
if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvars64.bat not found; run from VS x64 Developer Prompt or adjust path." }
if (-not (Test-Path -LiteralPath $Out)) { New-Item -ItemType Directory -Path $Out -Force | Out-Null }
$Out = (Resolve-Path $Out).Path

$incs = @(
    $imgui,
    (Join-Path $imgui 'backends'),
    $src,
    (Join-Path $src 'dx11'),
    (Join-Path $src 'camera_filters'),
    (Join-Path $src 'xefg'),
    (Join-Path $src 'xefg\inc'),
    (Join-Path $minhook 'include'),
    $pluginSdk,
    $VulkanInclude
) | ForEach-Object { "/I`"$_`"" }

$cSrcs = @(
    (Join-Path $minhook 'src\buffer.c'),
    (Join-Path $minhook 'src\hook.c'),
    (Join-Path $minhook 'src\trampoline.c'),
    (Join-Path $minhook 'src\hde\hde64.c')
) | ForEach-Object { "`"$_`"" }

$cppSrcs = @(
    (Join-Path $src 'ffx_core_reuse.cpp'),
    (Join-Path $src 'dx11\imgui_impl_dx11.cpp'),
    (Join-Path $src 'ngx_f18_backend.cpp'),
    (Join-Path $src 'ngx_nvidia_backend.cpp'),
    (Join-Path $src 'f5_engine\f5_engine_adapter.cpp'),
    (Join-Path $src 'camera_filters\auto_exposure.cpp'),
    (Join-Path $src 'camera_filters\cfx_state.cpp'),
    (Join-Path $src 'camera_filters\d3d12_worker_filter.cpp'),
    (Join-Path $src 'camera_filters\game_hdr.cpp'),
    (Join-Path $src 'camera_filters\histogram.cpp'),
    (Join-Path $src 'camera_filters\i18n.cpp'),
    (Join-Path $src 'camera_filters\json_lite.cpp'),
    (Join-Path $src 'camera_filters\luminance_readback.cpp'),
    (Join-Path $src 'camera_filters\lut.cpp'),
    (Join-Path $src 'camera_filters\perf_stats.cpp'),
    (Join-Path $src 'camera_filters\preset_store.cpp'),
    (Join-Path $src 'camera_filters\settings.cpp'),
    (Join-Path $src 'camera_filters\shaders_hlsl.cpp'),
    (Join-Path $src 'xefg\XeFG.cpp'),
    (Join-Path $src 'xefg\XeFGLoader.cpp'),
    (Join-Path $src 'xefg\WaveMatrix.cpp'),
    (Join-Path $src 'xefg\NetworkPort.cpp'),
    (Join-Path $src 'xefg\RealVendor.cpp'),
    (Join-Path $src 'xefg\Timing.cpp'),
    (Join-Path $src 'xefg\LogBridge.cpp'),
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imgui 'backends\imgui_impl_dx12.cpp'),
    (Join-Path $imgui 'backends\imgui_impl_vulkan.cpp')
) | ForEach-Object { "`"$_`"" }

$cl = @(
    'cl /MP4 /nologo /LD /O2 /Ob2 /MT /GR /EHsc /std:c++20 /utf-8',
    '/DWIN32 /D_WINDOWS /DNDEBUG /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN',
    '/DTWO_RADEON_NR_VULKAN_WORKER /Dffx_on_core_EXPORTS /DCMAKE_INTDIR="Release" /DIMGUI_IMPL_VULKAN_NO_PROTOTYPES',
    ($incs -join ' '),
    ($cSrcs -join ' '),
    ($cppSrcs -join ' '),
    "`"$Out\profile.obj`"",
    "/Fo`"$Out\\`" /Fd`"$Out\vc.pdb`"",
    '/link',
    "`"$Out\NativeAco.res`"",
    "/IMPLIB:`"$Out\2radeonnr_vulkan_worker.lib`"",
    "/OUT:`"$Out\2radeonnr_vulkan_worker.dll`"",
    '/MACHINE:x64 d3d12.lib dxgi.lib dxguid.lib dxcore.lib dcomp.lib d3d11.lib d3dcompiler.lib psapi.lib',
    'kernel32.lib user32.lib gdi32.lib winspool.lib shell32.lib ole32.lib oleaut32.lib uuid.lib comdlg32.lib advapi32.lib'
) -join ' '

$prof = Join-Path $src 'camera_filters\profile.cpp'
$cmd = "`"$vcvars`" >nul 2>&1 && cd /d `"$src`" && rc.exe /nologo /I xefg /fo `"$Out\NativeAco.res`" xefg\NativeAco.rc && cl /nologo /c /O2 /MT /EHsc /std:c++20 /Zc:char8_t- /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DNDEBUG `"$prof`" /Fo`"$Out\profile.obj`" && $cl"
& cmd.exe /c $cmd
if ($LASTEXITCODE -ne 0) { throw "compile failed exit=$LASTEXITCODE" }
$dll = Join-Path $Out '2radeonnr_vulkan_worker.dll'
Write-Host "[build-vulkan-worker] OK $((Get-Item $dll).Length) bytes -> $dll"
