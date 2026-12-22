param(
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][string]$BaseAssets,
    [Parameter(Mandatory)][string]$Out,
    [string]$Config = (Join-Path $PSScriptRoot '../../configs/dlssnr-amd.ini')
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
$destData = Join-Path $outPath 'dlssnr-amd'
foreach($required in 'aco/rdna4/records','aco/rdna3/records','aco/rdna3/CC_SMALL_FP8_OPTIMIZED-performance/shaders','aco/rdna3/CC_SMALL_FP8_OPTIMIZED-ultra/shaders/vit-int4.txt','shaders/renodx/renodx_fov_guides.spv','shaders/renodx/renodx_prep_encode_fov.spv','shaders/renodx/renodx_prep_encode.spv') {
    if(!(Test-Path -LiteralPath (Join-Path $sourceData $required))){throw "Missing 0.1.1 resource: $required"}
}
foreach($arch in 'rdna3','rdna4'){
    $outer=Get-Item -LiteralPath "$sourceData/aco/$arch/d3d12_outer.nra"
    if(!$outer.Length){throw "Empty D3D12 outer ACO archive: $arch"}
}
foreach($style in 'renodx','wilsjo2'){
    foreach($shader in 'il','il0','il_carry16f','il_carry32f','il_carryr32f'){
        if(!(Test-Path -LiteralPath "$sourceData/shaders/$style/$($style)_$shader.spv")){throw "Missing $style $shader"}
    }
}
New-Item -ItemType Directory -Path $outPath | Out-Null
Copy-Item -LiteralPath $sourceData -Destination $destData -Recurse
foreach($name in $small,$silver){
    Copy-Item -LiteralPath "$assets/$name.bin" -Destination $destData
    $model = $name + '_OPTIMIZED'
    $expected = Expected-Hash "$pkg/$model/$model.bin.sha256"
    if(Test-Path -LiteralPath "$assets/$model.bin"){
        Check-Hash "$assets/$model.bin" $expected
        Copy-Item -LiteralPath "$assets/$model.bin" -Destination $destData
    } else {
        New-DeltaWeights "$assets/$name.bin" "$pkg/$model/$model.delta" "$destData/$model.bin"
    }
    Check-Hash "$destData/$model.bin" $expected
    $variants=@('_INT4')
    if($name -eq $small){$variants+='_INT4_SINK'}
    foreach($variant in $variants){
        $bin="$model$variant.bin"
        $expected=Expected-Hash "$pkg/model-tools/$bin.sha256"
        if(Test-Path -LiteralPath "$assets/$bin"){
            Check-Hash "$assets/$bin" $expected
            Copy-Item -LiteralPath "$assets/$bin" -Destination $destData
        }else{
            $opts=@('--network',$model)
            if($variant -eq '_INT4_SINK'){$opts+='--sink'}
            & "$pkg/model-tools/dlssnr-int4-weights.exe" @opts "$destData/$model.bin" "$destData/$model-ultra" "$destData/$bin"
            if($LASTEXITCODE){throw "Failed to generate $bin"}
        }
        Check-Hash "$destData/$bin" $expected
    }
}
# Keep optional local experimental presets. Never replace stock performance, ultra or ACO records.
$extra=Join-Path $PSScriptRoot '../../assets/rdna3-ultra-new/dlssnr-amd/aco/rdna3'
$rd3=Join-Path $destData 'aco/rdna3'
if(Test-Path -LiteralPath $extra){
    foreach($dir in 'CC_SMALL_FP8_OPTIMIZED-experimental','CC_SILVER_AARDWOLD_OPTIMIZED-experimental','int4/records','records','shells'){
        foreach($file in Get-ChildItem -LiteralPath "$extra/$dir" -File -Recurse){
            $target=Join-Path $rd3 ([IO.Path]::GetRelativePath($extra,$file.FullName))
            if(Test-Path -LiteralPath $target){continue}
            New-Item -ItemType Directory -Force -Path (Split-Path $target) | Out-Null
            Copy-Item -LiteralPath $file.FullName -Destination $target
        }
    }
}
Copy-Item -LiteralPath $Config -Destination "$outPath/dlssnr-amd.ini"
"Prepared and verified 0.1.1-alpha-hotfix resources: $outPath"
