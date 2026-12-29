param(
    [Parameter(Mandatory = $true)][string]$VulkanInclude,
    [string]$Out = (Join-Path $PSScriptRoot '..\out\vulkan-provider'),
    [switch]$Probe,
    [switch]$HudProbe,
    [string]$VulkanLibrary
)

$ErrorActionPreference = 'Stop'
$project = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$VulkanInclude = (Resolve-Path -LiteralPath $VulkanInclude).Path
if ($VulkanLibrary) { $VulkanLibrary = (Resolve-Path -LiteralPath $VulkanLibrary).Path }
if (-not (Test-Path -LiteralPath (Join-Path $VulkanInclude 'vulkan\vulkan.h') -PathType Leaf)) {
    throw "Vulkan headers not found in $VulkanInclude"
}

$vcvars = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $vcvars) { throw 'Visual Studio x64 C++ tools not found.' }
if (-not (Test-Path -LiteralPath $Out)) { New-Item -ItemType Directory -Path $Out | Out-Null }
$Out = (Resolve-Path -LiteralPath $Out).Path

$src = Join-Path $project 'src'
$pluginSdk = Join-Path $project 'third_party\optiscaler-plugin-sdk'
$target = Join-Path $Out '2radeonnr_vk.asi'
$args = @(
    '/nologo /LD /O2 /MT /EHsc /W4 /std:c++20 /utf-8'
    '/DNOMINMAX /DWIN32_LEAN_AND_MEAN /DVK_USE_PLATFORM_WIN32_KHR'
    "/I""$src"" /I""$pluginSdk"" /I""$VulkanInclude"""
    """$src\vulkan\vulkan_provider.cpp"" ""$src\vulkan\vulkan_interop.cpp"" ""$src\vulkan\vulkan_present_copy.cpp"""
    """$src\vulkan\vulkan_shared_resources.cpp"" ""$src\vulkan\vulkan_b_capture.cpp"" ""$src\vulkan\vulkan_compute.cpp"""
    '/link /MACHINE:x64 dxgi.lib dxguid.lib dxcore.lib d3d12.lib user32.lib'
    "/OUT:""$target"" /IMPLIB:""$Out\2radeonnr_vk.lib"""
) -join ' '

Push-Location -LiteralPath $Out
try {
    $command = '"{0}" >nul && cl {1}' -f $vcvars,$args
    & cmd.exe /c $command
    if ($LASTEXITCODE -ne 0) { throw "Vulkan provider compile failed ($LASTEXITCODE)." }
    if ($Probe -or $VulkanLibrary -or $HudProbe) {
        $probeName = 'vulkan_interop_probe'
        $probeLibrary = ''
        if ($VulkanLibrary) {
            $probeName = 'vulkan_rr_guides_probe'
            $probeLibrary = '"{0}"' -f $VulkanLibrary
        }
        $probeMode = ''
        if ($HudProbe) {
            if ($VulkanLibrary) { throw 'Use -HudProbe separately from -VulkanLibrary.' }
            $probeMode = '/DNR_VK_HUD_PROBE'
        }
        $probeArgs = @(
            $probeMode
            '/nologo /O2 /MT /EHsc /W4 /std:c++20 /utf-8'
            '/DNOMINMAX /DWIN32_LEAN_AND_MEAN /DVK_USE_PLATFORM_WIN32_KHR'
            "/I""$src"" /I""$src\vulkan"" /I""$VulkanInclude"""
            """$project\verification\$probeName.cpp"" ""$src\vulkan\vulkan_compute.cpp"" ""$src\vulkan\vulkan_shared_resources.cpp"" ""$src\vulkan\vulkan_present_copy.cpp"" ""$src\vulkan\vulkan_interop.cpp"""
            '/link /MACHINE:x64 dxgi.lib dxguid.lib dxcore.lib d3d12.lib user32.lib'
            $probeLibrary
            "/OUT:""$Out\$probeName.exe"""
        ) -join ' '
        $probeCommand = '"{0}" >nul && cl {1}' -f $vcvars,$probeArgs
        & cmd.exe /c $probeCommand
        if ($LASTEXITCODE -ne 0) { throw "Vulkan probe compile failed ($LASTEXITCODE)." }
    }
} finally {
    Pop-Location
}
Get-Item -LiteralPath $target
