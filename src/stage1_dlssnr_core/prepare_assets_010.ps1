param(
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][string]$BaseAssets,
    [Parameter(Mandatory)][string]$Out,
    [string]$Config = (Join-Path $PSScriptRoot '../../configs/dlssnr-amd.ini'),
    [string]$Upstream,
    [string]$Glslang
)
$ErrorActionPreference = 'Stop'
$pkg = (Resolve-Path -LiteralPath $Package).Path
$assets = (Resolve-Path -LiteralPath $BaseAssets).Path
$outPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
if (Test-Path -LiteralPath $outPath) { throw "Use a new output folder: $outPath" }

function Check-Hash([string]$Path, [string]$Expected) {
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Expected) {
        throw "SHA-256 mismatch: $Path"
    }
}
function Expected-Hash([string]$Path) {
    $value = ((Get-Content -LiteralPath $Path -Raw).Trim() -split '\s+')[0]
    if ($value -notmatch '^[a-fA-F0-9]{64}$') { throw "Invalid checksum file: $Path" }
    $value
}

# Reuse the official patch function in isolation. No installer entry point runs.
$tokens = $null
$errors = $null
$installer = [Management.Automation.Language.Parser]::ParseFile((Join-Path $pkg 'install.ps1'),
    [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw 'The installer supplied with the package did not parse.' }
$deltaFunction = @($installer.FindAll({
    param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'New-DeltaWeights'
}, $false))
if ($deltaFunction.Count -ne 1) { throw 'Expected one official New-DeltaWeights helper.' }
. ([scriptblock]::Create($deltaFunction[0].Extent.Text))

$small = 'CC_SMALL_FP8'
$silver = 'CC_SILVER_AARDWOLD'
Check-Hash (Join-Path $assets "$small.bin") '7E966E2639DBEC6596AA0BAC3B8761137D2C40CA8CB4ACA30DF7CA10043C6E33'
Check-Hash (Join-Path $assets "$silver.bin") '2B41C888CF4155B8958C665BA64018AB0BD25C85FC71A2B6DB86D0D04D1F7FBD'
$sourceData = Join-Path $pkg 'dlssnr-amd'
$generator = Join-Path $pkg 'model-tools/dlssnr-int4-weights.exe'
$destData = Join-Path $outPath 'dlssnr-amd'
New-Item -ItemType Directory -Path $outPath -Force | Out-Null
Copy-Item -LiteralPath $sourceData -Destination $destData -Recurse
foreach ($base in @($small,$silver)) {
    $model = $base + '_OPTIMIZED'
    $baseFile = Join-Path $assets "$base.bin"
    $modelFile = Join-Path $destData "$model.bin"
    Copy-Item -LiteralPath $baseFile -Destination $destData
    New-DeltaWeights $baseFile (Join-Path $pkg "$model/$model.delta") $modelFile
    Check-Hash $modelFile (Expected-Hash (Join-Path $pkg "$model/$model.bin.sha256"))
    $tables = Join-Path $destData "$model-ultra"
    $int4 = Join-Path $destData "${model}_INT4.bin"
    & $generator --network $model $modelFile $tables $int4
    if ($LASTEXITCODE -ne 0) { throw "INT4 generation failed: $model" }
    Check-Hash $int4 (Expected-Hash (Join-Path $pkg "model-tools/${model}_INT4.bin.sha256"))
    if ($base -eq $small) {
        $sink = Join-Path $destData "${model}_INT4_SINK.bin"
        & $generator --network $model --sink $modelFile $tables $sink
        if ($LASTEXITCODE -ne 0) { throw "INT4 sink generation failed: $model" }
        Check-Hash $sink (Expected-Hash (Join-Path $pkg "model-tools/${model}_INT4_SINK.bin.sha256"))
    }
}

$ini = Get-Content -LiteralPath $Config -Raw -Encoding UTF8
$ini = $ini.Replace('CC_SMALL_FP8_EXPERIMENTAL','CC_SMALL_FP8_OPTIMIZED')
$oldSilver = [regex]::Match($ini, '(?m)^\s*OptimizedLayers[ \t]*=[ \t]*([^;\r\n]+)')
if ($ini -notmatch '(?m)^\[CC_SILVER_AARDWOLD_OPTIMIZED\]\s*$') {
    $value = if ($oldSilver.Success) { $oldSilver.Groups[1].Value.Trim() } else { '3' }
    $ini += "`r`n[CC_SILVER_AARDWOLD_OPTIMIZED]`r`nLayers = $value`r`n"
}
if ($ini -notmatch '(?m)^\[CC_SMALL_FP8_OPTIMIZED\]\s*$') {
    $ini += "`r`n[CC_SMALL_FP8_OPTIMIZED]`r`nLayers = 0`r`n"
}
$ini = [regex]::Replace($ini, '(?m)^(?:Small)?OptimizedLayers[ \t]*=.*(?:\r?\n|$)', '')
[IO.File]::WriteAllText((Join-Path $outPath 'dlssnr-amd.ini'), $ini, [Text.UTF8Encoding]::new($false))
$rdna3Overlay = Join-Path $PSScriptRoot '../../assets/rdna3-ultra-new/dlssnr-amd'
if (Test-Path -LiteralPath $rdna3Overlay -PathType Container) {
    Copy-Item -Path (Join-Path $rdna3Overlay '*') -Destination $destData -Recurse -Force
}
& (Join-Path $PSScriptRoot 'build_interleaved_011.ps1') -Out (Join-Path $destData 'shaders/renodx') `
    -Upstream $Upstream -Glslang $Glslang
"Prepared and verified 0.1.0-hotfix resources: $outPath"
