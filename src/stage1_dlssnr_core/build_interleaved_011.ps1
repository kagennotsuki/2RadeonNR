param(
    [Parameter(Mandatory)][string]$Out,
    [string]$Upstream,
    [string]$Glslang
)
$ErrorActionPreference = 'Stop'
if (!$Upstream) {
    $commit = 'c538883e79d0b13601f7ddd0d5e6e231bb619aa9'
    $Upstream = Join-Path $PSScriptRoot "../../../上游与参考/社区项目/DLSSNR-AMD-0.1.0-hotfix/DLSSNR-AMD-$commit-$commit"
}
if (!$Glslang) {
    $Glslang = (Get-Command glslang.exe,glslangValidator.exe -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1).Source
    if (!$Glslang) {
        $Glslang = Join-Path $PSScriptRoot '../../out/vulkan-menu-20261201/tools/glslang/bin/glslang.exe'
    }
}
$Glslang = (Resolve-Path -LiteralPath $Glslang).Path
$upstreamShaders = (Resolve-Path -LiteralPath (Join-Path $Upstream 'windows/shaders')).Path
$outPath = (New-Item -ItemType Directory -Force -Path $Out).FullName
$scratch = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('nr-il011-' + [guid]::NewGuid()))).FullName
try {
    $shaders = (New-Item -ItemType Directory -Path (Join-Path $scratch 'windows/shaders')).FullName
    Copy-Item -LiteralPath (Join-Path $upstreamShaders 'renodx-fast') -Destination $shaders -Recurse
    $rdna4 = (New-Item -ItemType Directory -Path (Join-Path $shaders 'rdna4')).FullName
    Copy-Item -LiteralPath (Join-Path $upstreamShaders 'rdna4/include') -Destination $rdna4 -Recurse

    # The original two shader hunks from TheAutomatic/DLSSNR-AMD ca359ee.
    $patch = Join-Path $PSScriptRoot 'mochizuki_011_interleaved.patch'
    Push-Location -LiteralPath $scratch
    try {
        & git apply --ignore-space-change $patch
        if ($LASTEXITCODE -ne 0) { throw 'Mochizuki 0.1.1 interleaved shader patch failed.' }
        foreach ($shader in @('il', 'il0')) {
            foreach ($grade in @('', '_ga')) {
                $defines = @()
                if ($grade) { $defines = @('-DNR_STYLE_GRADE_CLOSED') }
                & $Glslang -V --target-env vulkan1.3 @defines "windows/shaders/renodx-fast/$shader.comp" `
                    -o (Join-Path $scratch "renodx_${shader}${grade}.spv")
                if ($LASTEXITCODE -ne 0) { throw "Interleaved shader compile failed for $shader$grade." }
            }
        }
    } finally {
        Pop-Location
    }
    foreach ($shader in @('il', 'il_ga', 'il0', 'il0_ga')) {
        Copy-Item -LiteralPath (Join-Path $scratch "renodx_$shader.spv") -Destination $outPath -Force
    }
} finally {
    # Remove only the non-directory contents we created, then each directory from the inside out.
    Get-ChildItem -LiteralPath $scratch -File -Recurse | Remove-Item
    Get-ChildItem -LiteralPath $scratch -Directory -Recurse | Sort-Object { $_.FullName.Length } -Descending | Remove-Item
    Remove-Item -LiteralPath $scratch
}
