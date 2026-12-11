param(
    [Parameter(Mandatory = $true)][string]$Source,
    [string]$Out = (Join-Path $PSScriptRoot '..\out\cross-gpu-optiscaler')
)

$ErrorActionPreference = 'Stop'
$Source = (Resolve-Path -LiteralPath $Source).Path
$revision = 'a1e0e19335c1da2366d12ee2fdb9276daec7d080'
$patch = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\src\optiscaler_host\cross_gpu_present.patch')).Path
$head = & git -C $Source rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $head -ne $revision) {
    throw "Use an OptiScaler checkout at $revision with its pinned submodules."
}
$submodules = & git -C $Source submodule status --recursive
if ($LASTEXITCODE -ne 0 -or ($submodules -match '^[+-U]')) {
    throw 'Run git submodule update --init --recursive in the OptiScaler checkout.'
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$msbuild = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\Current\Bin\MSBuild.exe' |
    Select-Object -First 1
if ($LASTEXITCODE -ne 0 -or -not $msbuild) { throw 'Visual Studio MSBuild not found.' }

& git -C $Source apply --reverse --check $patch 2>$null
if ($LASTEXITCODE -ne 0) {
    & git -C $Source apply --check $patch
    if ($LASTEXITCODE -ne 0) { throw 'The patch does not match the OptiScaler checkout.' }
    & git -C $Source apply $patch
    if ($LASTEXITCODE -ne 0) { throw 'Applying the OptiScaler patch failed.' }
}

New-Item -ItemType Directory -Path $Out -Force | Out-Null
$Out = (Resolve-Path -LiteralPath $Out).Path
$log = Join-Path $Out 'build-optiscaler.log'
$solution = Join-Path $Source 'OptiScaler.sln'
& $msbuild $solution /m /p:Configuration=Release /p:Platform=x64 /verbosity:minimal "/fileLoggerParameters:LogFile=$log;Encoding=UTF-8"
if ($LASTEXITCODE -ne 0) { throw "OptiScaler build failed. See $log" }

$binary = Join-Path $Source 'x64\Release\a\OptiScaler.dll'
$target = Join-Path $Out 'OptiScaler.dll'
Copy-Item -LiteralPath $binary -Destination $target -Force
Get-Item -LiteralPath $target
