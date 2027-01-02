param(
    [Parameter(Mandatory = $true)][string]$Source,
    [string]$Out = (Join-Path $PSScriptRoot '..\out\cross-gpu-optiscaler')
)

$ErrorActionPreference = 'Stop'
$Source = (Resolve-Path -LiteralPath $Source).Path
$revision = '17fca3b9746a606f75f21b4c421c22468a50cd01'
$patchDir = Join-Path $PSScriptRoot '..\src\optiscaler_host'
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

function Test-PatchApplied([string]$Repo, [string]$PatchPath) {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & git -C $Repo apply --reverse --check $PatchPath 2>$null | Out-Null
        return ($LASTEXITCODE -eq 0)
    } finally {
        $ErrorActionPreference = $prev
    }
}

$present = Join-Path $patchDir 'cross_gpu_present_17fca3b9.patch'
$limit = Join-Path $patchDir 'vulkan_nr_frame_limit_17fca3b9.patch'
$decouple = Join-Path $patchDir 'vulkan_upscaler_decouple_17fca3b9.patch'
$dlssgHudless = Join-Path $patchDir 'cross_gpu_dlssg_hudless_17fca3b9.patch'
$reDx12Compat = Join-Path $patchDir 're_dx12_compat_17fca3b9.patch'
if (-not (Test-PatchApplied $Source $decouple)) {
    if (-not (Test-PatchApplied $Source $limit)) {
        if (-not (Test-PatchApplied $Source $present)) {
            & git -C $Source apply $present
            if ($LASTEXITCODE -ne 0) { throw 'Applying the cross-GPU Present patch failed.' }
        }
        & git -C $Source apply $limit
        if ($LASTEXITCODE -ne 0) { throw 'Applying the Vulkan frame limit patch failed.' }
    }
    & git -C $Source apply $decouple
    if ($LASTEXITCODE -ne 0) { throw 'Applying the Vulkan upscaler decouple patch failed.' }
}
if ((Test-Path -LiteralPath $dlssgHudless) -and -not (Test-PatchApplied $Source $dlssgHudless)) {
    & git -C $Source apply $dlssgHudless
    if ($LASTEXITCODE -ne 0) { throw 'Applying the cross-GPU DLSS-G HUDLess capture patch failed.' }
}
if ((Test-Path -LiteralPath $reDx12Compat) -and -not (Test-PatchApplied $Source $reDx12Compat)) {
    & git -C $Source apply $reDx12Compat
    if ($LASTEXITCODE -ne 0) { throw 'Applying the RE/DX12 compat patch failed.' }
}

$hudAuto = Join-Path $patchDir 'vulkan_hud_auto_17fca3b9.patch'
if (-not (Test-PatchApplied $Source $hudAuto)) {
    & git -C $Source apply $hudAuto
    if ($LASTEXITCODE -ne 0) { throw 'Applying Vulkan HUD observer patch failed.' }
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
