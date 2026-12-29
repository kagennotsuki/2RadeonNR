param(
    [string]$Out = (Join-Path $PSScriptRoot '../out/dx11-provider'),
    [string]$ReShadeInclude,
    [switch]$Verify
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
    $mh = Join-Path $repo 'third_party/minhook'
    $hooks = '/I"{0}/include" "{0}/src/buffer.c" "{0}/src/hook.c" "{0}/src/trampoline.c" "{0}/src/hde/hde64.c" "{1}/src/dx11/dx11_dxgi_hook.cpp" "{1}/src/dx11/dx11_hudcap.cpp"' -f $mh, $repo
    & cmd.exe /c "$compile $hooks $link /OUT:2radeonnr_dx11.asi"
    if ($LASTEXITCODE -ne 0) { throw "DX11 provider compile failed ($LASTEXITCODE)." }
    Get-Item -LiteralPath '2radeonnr_dx11.asi'
    if ($Verify) {
        $test = '"{0}" >nul && cl /nologo /O2 /MT /EHsc /std:c++20 /utf-8 /DNOMINMAX /DWIN32_LEAN_AND_MEAN "{1}/verification/dx11_hudcap_verify.cpp" dx11_dxgi_hook.obj dx11_hudcap.obj buffer.obj hook.obj trampoline.obj hde64.obj /link d3d11.lib dxgi.lib d3dcompiler.lib user32.lib /OUT:dx11_hudcap_verify.exe' -f $vcvars, $repo
        & cmd.exe /c $test
        if ($LASTEXITCODE -ne 0) { throw "DX11 test compile failed ($LASTEXITCODE)." }
        & .\dx11_hudcap_verify.exe
        if ($LASTEXITCODE -ne 0) { throw "DX11 verification failed ($LASTEXITCODE)." }
    }
    if ($ReShadeInclude) {
        $addOn = '/DTWO_RADEON_NR_RESHADE /external:I"{0}" /external:W0 "{1}\src\dx11\dx11_reshade.cpp"' -f $ReShadeInclude, $repo
        & cmd.exe /c "$compile $addOn $link /OUT:2radeonnr_dx11.addon64"
        if ($LASTEXITCODE -ne 0) { throw "DX11 ReShade addon compile failed ($LASTEXITCODE)." }
        Get-Item -LiteralPath '2radeonnr_dx11.addon64'
    }
} finally {
    Pop-Location
}
