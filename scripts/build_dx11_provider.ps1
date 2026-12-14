param(
    [string]$Out = (Join-Path $PSScriptRoot '../out/dx11-provider'),
    [string]$ReShadeInclude
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$build = (New-Item -ItemType Directory -Force $Out).FullName
if ($ReShadeInclude) { $ReShadeInclude = (Resolve-Path -LiteralPath $ReShadeInclude).Path }
$vcvars = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (!$vcvars) { throw 'Visual Studio x64 C++ tools not found.' }
Push-Location -LiteralPath $build
try {
    $compile = '"{0}" >nul && cl /nologo /LD /O2 /MT /EHsc /W4 /std:c++20 /utf-8 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"{1}\third_party\optiscaler-plugin-sdk" "{1}\src\dx11\dx11_capture.cpp"' -f $vcvars, $repo
    $link = '/link /MACHINE:x64 dxgi.lib dxguid.lib d3d12.lib d3dcompiler.lib user32.lib'
    & cmd.exe /c "$compile $link /OUT:2radeonnr_dx11.asi"
    if ($LASTEXITCODE -ne 0) { throw "DX11 provider compile failed ($LASTEXITCODE)." }
    Get-Item -LiteralPath '2radeonnr_dx11.asi'
    if ($ReShadeInclude) {
        $addOn = '/DTWO_RADEON_NR_RESHADE /external:I"{0}" /external:W0 "{1}\src\dx11\dx11_reshade.cpp"' -f $ReShadeInclude, $repo
        & cmd.exe /c "$compile $addOn $link /OUT:2radeonnr_dx11.addon64"
        if ($LASTEXITCODE -ne 0) { throw "DX11 ReShade addon compile failed ($LASTEXITCODE)." }
        Get-Item -LiteralPath '2radeonnr_dx11.addon64'
    }
} finally {
    Pop-Location
}
