# Build the unified 2RadeonNR worker (Vulkan + DX11) and optionally run DX11 menu verification.
param(
    [switch]$Verify,
    [string]$Out = (Join-Path $PSScriptRoot '..\..\out\dx11-provider\worker'),
    [string]$VulkanInclude = $(if ($env:VULKAN_SDK) { Join-Path $env:VULKAN_SDK 'Include' })
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$src  = Join-Path $repo 'src'
$imgui = Join-Path $repo 'third_party\imgui-1.90.9'
$minhook = Join-Path $repo 'third_party\minhook'
$pluginSdk = Join-Path $repo 'third_party\optiscaler-plugin-sdk'
if (-not $VulkanInclude -or -not (Test-Path -LiteralPath (Join-Path $VulkanInclude 'vulkan\vulkan.h'))) {
    throw 'Pass -VulkanInclude pointing to Vulkan-Headers/include, or set VULKAN_SDK.'
}
$VulkanInclude = (Resolve-Path -LiteralPath $VulkanInclude).Path

if (-not (Test-Path -LiteralPath $Out)) { New-Item -ItemType Directory -Path $Out -Force | Out-Null }
$Out = (Resolve-Path -LiteralPath $Out).Path

# Remove obsolete compile-time patched intermediates if left over from earlier parallel builds.
foreach ($stale in @('dx11_core_generated.inl', 'dx11_b_generated.inl', 'dx11_worker.obj')) {
    $p = Join-Path $Out $stale
    if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
}

& (Join-Path $repo 'scripts\build_vulkan_worker.ps1') -Out $Out -VulkanInclude $VulkanInclude
if ($LASTEXITCODE -ne 0) { throw "unified worker build failed exit=$LASTEXITCODE" }

if ($Verify) {
    $vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path -LiteralPath $vcvars)) {
        $vcvars = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
    }
    if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvars64.bat not found; run from VS x64 Developer Prompt or adjust path." }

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

    $test = Join-Path $repo 'verification\dx11_menu_verify.cpp'
    $objects = (Get-ChildItem -LiteralPath $Out -Filter '*.obj' |
        Where-Object { $_.Name -notin 'ffx_core_reuse.obj','dx11_worker.obj','dx11_menu_verify.obj' } |
        ForEach-Object { '"' + $_.FullName + '"' }) -join ' '

    $testCl = @(
        'cl /nologo /Od /Ob2 /MT /GR /EHsc /std:c++20 /utf-8',
        '/DWIN32 /D_WINDOWS /DNDEBUG /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN',
        '/DTWO_RADEON_NR_VULKAN_WORKER /Dffx_on_core_EXPORTS /DCMAKE_INTDIR="Release" /DIMGUI_IMPL_VULKAN_NO_PROTOTYPES',
        ($incs -join ' '),
        $objects,
        "`"$test`"",
        "/Fo`"$Out\\`" /Fd`"$Out\vc_verify.pdb`"",
        '/link',
        "/IMPLIB:`"$Out\dx11_menu_verify.lib`"",
        "/OUT:`"$Out\dx11_menu_verify.exe`"",
        '/MACHINE:x64 d3d12.lib dxgi.lib dxguid.lib dxcore.lib dcomp.lib d3d11.lib d3dcompiler.lib psapi.lib',
        'kernel32.lib user32.lib gdi32.lib winspool.lib shell32.lib ole32.lib oleaut32.lib uuid.lib comdlg32.lib advapi32.lib'
    ) -join ' '

    & cmd.exe /c "`"$vcvars`" >nul 2>&1 && cd /d `"$Out`" && $testCl && dx11_menu_verify.exe"
    if ($LASTEXITCODE -ne 0) { throw "DX11 menu test failed $LASTEXITCODE" }
}
