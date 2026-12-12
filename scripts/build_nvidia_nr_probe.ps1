param([string]$Out=(Join-Path $PSScriptRoot '..\out\nvidia-nr\probe'))
$ErrorActionPreference='Stop'
$repo=(Resolve-Path "$PSScriptRoot\..").Path
$vswhere='C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$vs=& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) {throw 'MSVC x64 not found'}
$vc="$vs\VC\Auxiliary\Build\vcvars64.bat"
$dest=(New-Item -ItemType Directory -Force $Out).FullName
Push-Location $dest
try {
    $cmd='"'+$vc+'" >nul && cl /nologo /std:c++20 /utf-8 /O2 /EHsc /MT /W4 /WX /DNOMINMAX "'+$repo+'\verification\nvidia_nr_probe.cpp" "'+$repo+'\src\ngx_nvidia_backend.cpp" /Fe:nvidia_nr_probe.exe /link d3d12.lib dxcore.lib advapi32.lib'
    & cmd.exe /c $cmd
    if($LASTEXITCODE){throw "build failed: $LASTEXITCODE"}
    Get-FileHash .\nvidia_nr_probe.exe
} finally { Pop-Location }
