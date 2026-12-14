param(
    [string]$UpstreamZip,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$RedOtterDir = 'E:\RedOtter',
    [string]$OpenNrCache = 'E:\opennr\数据文件夹\cache',
    [string]$TwoRadeonNrBuild,
    [string]$VulkanProvider,
    [string]$VulkanHost,
    [string]$RuntimeAssets,
    [string]$Archive
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$repo = Split-Path -Parent $PSScriptRoot
if ($TwoRadeonNrBuild) {
    $coreDll = Join-Path $TwoRadeonNrBuild 'core\dlssnr_core.dll'
    $dx12Asi = Join-Path $TwoRadeonNrBuild 'dx12-asi\2radeonnr.asi'
    $reDll   = Join-Path $TwoRadeonNrBuild 'dx12-asi\2radeonnr.dll'
    $vkWorkerDll = Join-Path $TwoRadeonNrBuild 'vulkan-worker\2radeonnr_vulkan_worker.dll'
    if (-not $VulkanProvider) { $VulkanProvider = Join-Path $TwoRadeonNrBuild 'vulkan-provider/2radeonnr_vk.asi' }
} else {
    $coreDll = Join-Path $repo 'prebuilt\dlssnr_core.dll'
    $dx12Asi = Join-Path $repo 'prebuilt\OptiScaler\plugins\2radeonnr.asi'
    $reDll   = Join-Path $repo 'prebuilt\reframework\plugins\2radeonnr.dll'
    $vkWorkerDll = Join-Path $repo 'prebuilt\vulkan\2radeonnr_vulkan_worker.dll'
    if (-not $VulkanProvider) { $VulkanProvider = Join-Path $repo 'prebuilt\vulkan\2radeonnr_vk.asi' }
}
if (-not $VulkanHost) { $VulkanHost = Join-Path $repo 'out/vulkan-menu-20261201/host/OptiScaler.dll' }
if (-not $RuntimeAssets) { $RuntimeAssets = Join-Path $repo 'out/dlssnr-010-migration/assets' }
if (-not $UpstreamZip) {
    $defaultZip = Join-Path (Split-Path -Parent $repo) '上游与参考\参考发布包\TheAutomatic-v2.1.0\OptiScaler-NR-Win-2.1.0.zip'
    if (Test-Path -LiteralPath $defaultZip -PathType Leaf) { $UpstreamZip = $defaultZip }
}
if (-not (Test-Path -LiteralPath $RedOtterDir -PathType Container)) { throw "RedOtter directory not found: $RedOtterDir" }
if (-not (Test-Path -LiteralPath $OpenNrCache -PathType Container)) { throw "OpenNR cache directory not found: $OpenNrCache" }

$openNrStaging = Get-ChildItem -LiteralPath (Join-Path $OpenNrCache 'staging') -Directory -Filter 'optiscaler.0.7.1-opennr*' | Select-Object -First 1 -ExpandProperty FullName
if (-not $openNrStaging) { throw "OpenNR staging directory (0.7.1-opennr) not found under $OpenNrCache\staging" }
$reFrameworkDir = Get-ChildItem -LiteralPath (Join-Path $OpenNrCache 'reframework-re9') -Directory | Select-Object -First 1 -ExpandProperty FullName
$reFrameworkLicDir = Get-ChildItem -LiteralPath (Join-Path $OpenNrCache 'reframework') -Directory | Select-Object -First 1 -ExpandProperty FullName
if (-not $reFrameworkDir -or -not $reFrameworkLicDir) { throw "OpenNR REFramework cache not found under $OpenNrCache" }

$out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$hostHash = '1B8CBDCF49CDD5F09714D70E359CD508DB995EB6F699EFD0C3737D9AD64694D1'
if ((Get-FileHash -LiteralPath $VulkanHost).Hash -ne $hostHash) { throw 'Vulkan host build hash mismatch.' }
if (Test-Path -LiteralPath $out) { throw "Choose a new output directory: $out" }

$vswhere = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'Microsoft Visual Studio/Installer/vswhere.exe'
$csc = & $vswhere -latest -products '*' -find 'MSBuild\Current\Bin\Roslyn\csc.exe' | Select-Object -First 1
if (-not $csc) { throw 'Visual Studio Roslyn compiler not found.' }
$framework = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319'
$references = @('System.dll', 'System.Core.dll', 'System.Drawing.dll', 'System.Management.dll',
    'System.Web.Extensions.dll', 'System.Windows.Forms.dll') | ForEach-Object { '/r:' + (Join-Path $framework $_) }

[void][IO.Directory]::CreateDirectory($out)
$exe = Join-Path $out '2RadeonNR-Installer.exe'
$sourceFiles = Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.cs' -File | ForEach-Object FullName
$compilerOptions = @('/nologo','/target:winexe','/platform:x64','/langversion:7.3','/optimize+','/codepage:65001',
    '/warnaserror+', "/win32manifest:$PSScriptRoot\app.manifest", "/out:$exe")
& $csc @compilerOptions @references @sourceFiles
if ($LASTEXITCODE -ne 0) { throw "Installer compile failed: $LASTEXITCODE" }
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'App.config') -Destination "$exe.config"
Copy-Item -LiteralPath (Join-Path $PSScriptRoot '使用帮助.txt') -Destination $out

$files = [Collections.Generic.List[object]]::new()
$legacy = @{}
$proxyNames = @('dxgi.dll','d3d12.dll','OptiScaler.dll','version.dll','winmm.dll','dbghelp.dll',
                'wininet.dll','winhttp.dll','dinput8.dll','xinput1_3.dll','xinput1_4.dll','nvngx.dll')

function Add-Legacy([string]$Target, [string]$Hash) {
    if (-not $legacy.ContainsKey($Target)) { $legacy[$Target] = [Collections.Generic.HashSet[string]]::new() }
    [void]$legacy[$Target].Add($Hash)
}

function Get-Destination([string]$Relative) {
    $destination = Join-Path $out $Relative
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination))
    return $destination
}

function Register-Payload([string]$Relative, [string]$Target, [string]$Group, [string]$Absolute) {
    $hash = (Get-FileHash -LiteralPath $Absolute).Hash
    $files.Add([ordered]@{ Source = $Relative; Target = $Target; Hash = $hash; Group = $Group })
    if ($Group -in 'host','vkhost','rehost') {
        foreach ($proxy in $proxyNames) { Add-Legacy $proxy $hash }
    } elseif ($Group -notin 'optiini','reoptiini','nrini','modeltools') { Add-Legacy $Target $hash }
}

function Add-Local([string]$InputFile, [string]$Target, [string]$Group, [string]$Origin) {
    if (-not (Test-Path -LiteralPath $InputFile -PathType Leaf)) { throw "Required payload file missing: $InputFile" }
    $name = "payload\$Origin\$Group\$Target"
    $destination = Get-Destination $name
    Copy-Item -LiteralPath $InputFile -Destination $destination
    Register-Payload $name $Target $Group $destination
}

# ==============================================================================
# 1. RedOtter (TheAutomatic 2.3.0-alpha1 / E:\RedOtter) -> payload\redotter\
#    用于普通 DX12 游戏的 OptiScaler + OpenRR，以及仅安装 OptiScaler 路线
# ==============================================================================
Add-Local (Join-Path $RedOtterDir 'OptiScaler.dll') 'OptiScaler.dll' 'host' 'redotter'
Add-Local (Join-Path $RedOtterDir 'OptiScaler.ini') 'OptiScaler.ini' 'optiini' 'redotter'

$redOtterBaseLibs = @(
    'amd_fidelityfx_framegeneration_dx12.dll', 'amd_fidelityfx_loader_dx12.dll',
    'amd_fidelityfx_upscaler_dx12.dll', 'dlssg_to_fsr3_amd_is_better.dll',
    'libxell.dll', 'libxess.dll', 'libxess_dx11.dll', 'libxess_fg.dll',
    'D3D12_OptiScaler\D3D12Core.dll'
)
foreach ($lib in $redOtterBaseLibs) {
    Add-Local (Join-Path $RedOtterDir "OptiScaler\$lib") "OptiScaler\$lib" 'base' 'redotter'
}
foreach ($vkLib in @('amd_fidelityfx_framegeneration_vk.dll','amd_fidelityfx_loader_vk.dll','amd_fidelityfx_upscaler_vk.dll')) {
    Add-Local (Join-Path $RedOtterDir "OptiScaler\$vkLib") "OptiScaler\$vkLib" 'vkbase' 'redotter'
}
# RedOtter 内置 DX12 OpenRR (openrr-amd.asi + openrr-amd.ini + openrr-amd/*；nvngx_dlssd.dll 由游戏目录或用户提供)
Add-Local (Join-Path $RedOtterDir 'OptiScaler\plugins\openrr-amd.asi') 'OptiScaler\plugins\openrr-amd.asi' 'dxopenrr' 'redotter'
# OptiPatcher (DLSS 伪装增强 / 原生 ASI 插件，优先选取 updates\ 中更新版本并保留双版本历史指纹)
$optiPatcherCandidates = @(
    (Join-Path $RedOtterDir 'updates\OptiPatcher.asi'),
    (Join-Path $RedOtterDir 'OptiScaler\plugins\OptiPatcher.asi')
) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf }
$optiPatcherSrc = $optiPatcherCandidates |
    Sort-Object { (Get-Item -LiteralPath $_).LastWriteTimeUtc } -Descending |
    Select-Object -First 1
if (-not $optiPatcherSrc) { throw "Required OptiPatcher.asi missing under $RedOtterDir" }
Add-Local $optiPatcherSrc 'OptiScaler\plugins\OptiPatcher.asi' 'optipatcher' 'redotter'
foreach ($cand in $optiPatcherCandidates) {
    Add-Legacy 'OptiScaler\plugins\OptiPatcher.asi' (Get-FileHash -LiteralPath $cand).Hash
}
Add-Local (Join-Path $RedOtterDir 'openrr-amd.ini') 'openrr-amd.ini' 'dxopenrr' 'redotter'
$redOtterRrDir = (Resolve-Path -LiteralPath (Join-Path $RedOtterDir 'openrr-amd')).Path
foreach ($rrFile in (Get-ChildItem -LiteralPath $redOtterRrDir -Recurse -File)) {
    if ($rrFile.Name -ieq 'nvngx_dlssd.dll') { continue }
    $rel = $rrFile.FullName.Substring($redOtterRrDir.Length + 1)
    Add-Local $rrFile.FullName "openrr-amd\$rel" 'dxopenrr' 'redotter'
}
$cjkFont = Join-Path $RedOtterDir 'dlssnr-amd\lang\fonts\NotoSansCJKsc-Regular.ttf'
$rrCjkFont = Join-Path $redOtterRrDir 'lang\fonts\NotoSansCJKsc-Regular.ttf'
if ((Test-Path -LiteralPath $cjkFont -PathType Leaf) -and -not (Test-Path -LiteralPath $rrCjkFont -PathType Leaf)) {
    Add-Local $cjkFont 'openrr-amd\lang\fonts\NotoSansCJKsc-Regular.ttf' 'dxopenrr' 'redotter'
}
# RedOtter 模型转换工具与差分表（从用户提供的 nvngx_dlssnr.dll 提取/生成 .bin 与 INT4 权重）
foreach ($mtFile in (Get-ChildItem -LiteralPath (Join-Path $RedOtterDir 'model-tools') -File)) {
    Add-Local $mtFile.FullName $mtFile.Name 'modeltools' 'redotter'
}
foreach ($deltaDir in @('CC_SILVER_AARDWOLD_OPTIMIZED', 'CC_SMALL_FP8_OPTIMIZED')) {
    $dPath = Join-Path $RedOtterDir $deltaDir
    foreach ($df in (Get-ChildItem -LiteralPath $dPath -File)) {
        Add-Local $df.FullName ("$deltaDir\" + $df.Name) 'modeltools' 'redotter'
    }
    $ultraDir = (Resolve-Path -LiteralPath (Join-Path $RedOtterDir "dlssnr-amd\$deltaDir-ultra")).Path
    foreach ($uf in (Get-ChildItem -LiteralPath $ultraDir -Recurse -File)) {
        $rel = $uf.FullName.Substring($ultraDir.Length + 1)
        Add-Local $uf.FullName ("$deltaDir-ultra\$rel") 'modeltools' 'redotter'
    }
}

# ==============================================================================
# 2. OpenNR (zmodelerlover/OpenNR-Installer / E:\opennr) -> payload\opennr\
#    用于 RE 引擎游戏 (re9.exe) 的 OptiScaler 0.7.1-opennr + OpenRR 0.1.8 + REFramework
# ==============================================================================
Add-Local (Join-Path $openNrStaging 'OptiScaler.dll') 'OptiScaler.dll' 'rehost' 'opennr'
Add-Local (Join-Path $openNrStaging 'OptiScaler.ini') 'OptiScaler.ini' 'reoptiini' 'opennr'
Add-Local (Join-Path $openNrStaging 'D3D12_OptiScaler\D3D12Core.dll') 'OptiScaler\D3D12_OptiScaler\D3D12Core.dll' 'rebase' 'opennr'
foreach ($libFile in (Get-ChildItem -LiteralPath (Join-Path $openNrStaging 'OptiScaler') -File)) {
    Add-Local $libFile.FullName ("OptiScaler\" + $libFile.Name) 'rebase' 'opennr'
}
Add-Local (Join-Path $openNrStaging 'OpenNrRrRuntime.dll') 'OpenNrRrRuntime.dll' 'reopenrr' 'opennr'
foreach ($expFile in (Get-ChildItem -LiteralPath (Join-Path $openNrStaging 'experimental_lighting') -File)) {
    Add-Local $expFile.FullName ("experimental_lighting\" + $expFile.Name) 'reopenrr' 'opennr'
}
$openNrDirMap = @(
    @('opennr-rr.aco', 'opennr-rr\aco'),
    @('opennr-rr.aco.gfx1200.openrr-d3d12-v1', 'opennr-rr\aco\gfx1200\openrr-d3d12-v1'),
    @('opennr-rr.aco.gfx1201.openrr-d3d12-v1', 'opennr-rr\aco\gfx1201\openrr-d3d12-v1'),
    @('opennr-rr.shaders', 'opennr-rr\shaders'),
    @('opennr-rr.shaders-aco', 'opennr-rr\shaders-aco'),
    @('opennr-rr.shaders-gfx11', 'opennr-rr\shaders-gfx11')
)
foreach ($pair in $openNrDirMap) {
    $srcDir = Join-Path $openNrStaging $pair[0]
    if (-not (Test-Path -LiteralPath $srcDir -PathType Container)) { throw "Missing OpenNR staging folder: $srcDir" }
    foreach ($f in (Get-ChildItem -LiteralPath $srcDir -Recurse -File)) {
        $rel = $f.FullName.Substring($srcDir.Length + 1)
        Add-Local $f.FullName ($pair[1] + '\' + $rel) 'reopenrr' 'opennr'
    }
}
Add-Local (Join-Path $reFrameworkDir 'reframework\dinput8.dll') 'dinput8.dll' 'reframework_fw' 'opennr'
Add-Local (Join-Path $reFrameworkLicDir 'reframework\LICENSE.txt') 'REFramework-LICENSE.txt' 'reframework_fw' 'opennr'

# ==============================================================================
# 3. 2RadeonNR (本项目跨卡 NR 运行时与插件) -> payload\2radeonnr\
# ==============================================================================
Add-Local $VulkanHost 'OptiScaler.dll' 'vkhost' '2radeonnr'
Add-Local (Join-Path $RedOtterDir 'OptiScaler\amd_fidelityfx_upscaler_vk.dll') 'OptiScaler\amd_fidelityfx_upscaler_vk_2radeonnr.dll' 'vulkan' '2radeonnr'
Add-Local $coreDll 'dlssnr_core.dll' 'nr' '2radeonnr'
Add-Local $dx12Asi 'OptiScaler\plugins\2radeonnr.asi' 'dx12' '2radeonnr'
Add-Local $reDll 'reframework\plugins\2radeonnr.dll' 'reframework' '2radeonnr'
Add-Local $vkWorkerDll '2radeonnr_vulkan_worker.dll' 'vulkan' '2radeonnr'
Add-Local $VulkanProvider 'OptiScaler\plugins\2radeonnr_vk.asi' 'vulkan' '2radeonnr'
Add-Local (Join-Path $repo 'configs\dlssnr-amd.ini') 'dlssnr-amd.ini' 'nrini' '2radeonnr'
Add-Local (Join-Path $repo 'configs\xess_proxy.gpu.txt') 'xess_proxy.gpu.txt' 'nr' '2radeonnr'
Add-Local (Join-Path $RuntimeAssets 'LICENSE-DLSSNR-AMD.txt') 'LICENSE-DLSSNR-AMD.txt' 'nr' '2radeonnr'

$runtime = (Resolve-Path -LiteralPath (Join-Path $RuntimeAssets 'dlssnr-amd')).Path
foreach ($folderDir in (Get-ChildItem -LiteralPath $runtime -Directory | Where-Object { $_.Name -ne 'aco-cache' })) {
    foreach ($asset in (Get-ChildItem -LiteralPath $folderDir.FullName -Recurse -File)) {
        if ($asset.Name -like 'CC_*.bin') { continue }
        if ($asset.Extension -in '.spv','.nra','.nrp','.iu4','.txt','.bin','.cache') {
            $path = $asset.FullName.Substring($runtime.Length + 1)
            Add-Local $asset.FullName ("dlssnr-amd\$path") 'nr' '2radeonnr'
        }
    }
}

# ==============================================================================
# 4. 历史指纹采集（用于接管/清理旧安装与防双插件冲突）
# ==============================================================================
if ($UpstreamZip -and (Test-Path -LiteralPath $UpstreamZip -PathType Leaf)) {
    $zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $UpstreamZip).Path)
    try {
        foreach ($entry in $zip.Entries) {
            $name = $entry.FullName
            if ($name -match '^(?:OptiScaler/.+\.(?:dll|asi|txt|bat)|dlssnr-amd/(?:aco|shaders|lang)/.+\.(?:nra|nrp|spv|iu4|txt)|model-tools/.+\.exe|Uninstall_OptiScaler_NR\.(?:bat|ps1)|xess-compat\.ps1|mochizuki-owned\.txt|Mochizuki-Model\.bat)$') {
                $inputStream = $entry.Open()
                $sha = [Security.Cryptography.SHA256]::Create()
                try {
                    $hash = [BitConverter]::ToString($sha.ComputeHash($inputStream)).Replace('-', '')
                    Add-Legacy ($name.Replace('/', '\')) $hash
                    if ($name -eq 'OptiScaler/plugins/dlssnr-amd.asi') {
                        Add-Legacy 'dlssnr-amd.asi' $hash
                        Add-Legacy 'plugins\dlssnr-amd.asi' $hash
                    }
                } finally { $sha.Dispose(); $inputStream.Dispose() }
            }
        }
    } finally { $zip.Dispose() }
}

$mappings = @(
    @('dlssnr_core.dll', 'prebuilt/dlssnr_core.dll', (Join-Path $RuntimeAssets 'dlssnr_core.dll')),
    @('OptiScaler\plugins\2radeonnr.asi', 'prebuilt/OptiScaler/plugins/2radeonnr.asi'),
    @('reframework\plugins\2radeonnr.dll', 'prebuilt/reframework/plugins/2radeonnr.dll', $reDll),
    @('OptiScaler\plugins\2radeonnr_vk.asi', 'prebuilt/vulkan/2radeonnr_vk.asi', $VulkanProvider),
    @('2radeonnr_vulkan_worker.dll', 'prebuilt/vulkan/2radeonnr_vulkan_worker.dll', $vkWorkerDll)
)
Add-Legacy 'amd_fidelityfx_upscaler_dx12.dll' '6ECBD9A887D313A071266A4C44CAF1A9F956FF4DA5D9B01388A560424A2B696B'
Add-Legacy 'OptiScaler\plugins\2radeonnr.asi' 'B8072918552ED6164BAECA0A07773FB4EDE9E026BFABE0F55E6BC83D72E20D99'
Add-Legacy 'OptiScaler\plugins\2radeonnr.asi' 'A48E700BFA76473D03E9B6BC5946BAB432B0F99FE4AB34A7FBF110B7BBDA0003'
Add-Legacy 'reframework\plugins\2radeonnr.dll' 'B8072918552ED6164BAECA0A07773FB4EDE9E026BFABE0F55E6BC83D72E20D99'
Add-Legacy 'reframework\plugins\2radeonnr.dll' 'A48E700BFA76473D03E9B6BC5946BAB432B0F99FE4AB34A7FBF110B7BBDA0003'
Add-Legacy '2radeonnr_vulkan_worker.dll' '49C1E92D9DAE89AF8C23C6C3F0381033946C105B7CD28943AA4E8E2009317630'
foreach ($mapping in $mappings) {
    foreach ($file in ($mapping | Select-Object -Skip 1)) {
        if (-not [IO.Path]::IsPathRooted($file)) { $file = Join-Path $repo $file }
        if (Test-Path -LiteralPath $file -PathType Leaf) { Add-Legacy $mapping[0] (Get-FileHash -LiteralPath $file).Hash }
    }
}
$legacyByName = @{
    'cogpu_nr.asi' = 'OptiScaler\plugins\cogpu_nr.asi'
    'cogpu_nr.dll' = 'reframework\plugins\cogpu_nr.dll'
    'cogpu_nr_vk.asi' = 'OptiScaler\plugins\cogpu_nr_vk.asi'
    'cogpu_vulkan_worker.dll' = 'cogpu_vulkan_worker.dll'
    'amd_fidelityfx_upscaler_vk_cogpu.dll' = 'OptiScaler\amd_fidelityfx_upscaler_vk_cogpu.dll'
    '2radeonnr.asi' = 'OptiScaler\plugins\2radeonnr.asi'
    '2radeonnr.dll' = 'reframework\plugins\2radeonnr.dll'
    '2radeonnr_vk.asi' = 'OptiScaler\plugins\2radeonnr_vk.asi'
    '2radeonnr_vulkan_worker.dll' = '2radeonnr_vulkan_worker.dll'
    'dlssnr_core.dll' = 'dlssnr_core.dll'
}
$scanRoots = @((Join-Path $repo 'out'), (Join-Path (Split-Path -Parent $repo) '历史与阶段归档')) | Where-Object { Test-Path -LiteralPath $_ }
if ($scanRoots.Count -gt 0) {
    foreach ($oldFile in (Get-ChildItem -Path $scanRoots -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $legacyByName.ContainsKey($_.Name) })) {
        Add-Legacy $legacyByName[$oldFile.Name] (Get-FileHash -LiteralPath $oldFile.FullName).Hash
    }
}
$legacyValues = @{}
foreach ($key in $legacy.Keys) { $legacyValues[$key] = @($legacy[$key] | Sort-Object) }
$payload = [ordered]@{ Version = '2RadeonNR · 2026-12-08 · RedOtter + OpenNR'; Files = $files.ToArray(); Legacy = $legacyValues }
[IO.File]::WriteAllText((Join-Path $out 'payload.json'), ($payload | ConvertTo-Json -Depth 6 -Compress), [Text.UTF8Encoding]::new($false))

# ==============================================================================
# 5. 许可文件与来源说明目录（严格区分 RedOtter / OpenNR / 2RadeonNR）
# ==============================================================================
if (Test-Path -LiteralPath (Join-Path $RedOtterDir 'Licenses') -PathType Container) {
    foreach ($lic in (Get-ChildItem -LiteralPath (Join-Path $RedOtterDir 'Licenses') -File)) {
        Copy-Item -LiteralPath $lic.FullName -Destination (Get-Destination ('Licenses\RedOtter\' + $lic.Name))
    }
}
foreach ($rootLic in @('LICENSE', 'NOTICE')) {
    $pLic = Join-Path $RedOtterDir $rootLic
    if (Test-Path -LiteralPath $pLic -PathType Leaf) {
        Copy-Item -LiteralPath $pLic -Destination (Get-Destination ('Licenses\RedOtter\' + $rootLic))
    }
}
$permMd = Join-Path $openNrStaging 'opennr-rr.aco\THEAUTOMATIC-PERMISSION.md'
if (Test-Path -LiteralPath $permMd -PathType Leaf) {
    Copy-Item -LiteralPath $permMd -Destination (Get-Destination 'Licenses\OpenNR\THEAUTOMATIC-PERMISSION.md')
}
Copy-Item -LiteralPath (Join-Path $reFrameworkLicDir 'reframework\LICENSE.txt') -Destination (Get-Destination 'Licenses\OpenNR\REFramework-LICENSE.txt')
$openNrGpl = 'E:\RedOtter\Licenses\OptiScaler_LICENSE.txt'
if (Test-Path -LiteralPath $openNrGpl -PathType Leaf) {
    Copy-Item -LiteralPath $openNrGpl -Destination (Get-Destination 'Licenses\OpenNR\OptiScaler_GPL3_LICENSE.txt')
}
$openNrSourceText = @"
OpenNR Upstream Source & Redistribution Notices
==============================================

1. OpenNR-Installer (launcher / installer bundle)
   Upstream: https://github.com/zmodelerlover/OpenNR-Installer

2. OpenNR-OptiScaler (0.7.1-opennr, GPL-3.0)
   Upstream: https://github.com/MatheusFerreiraS/OpenNR-OptiScaler
   License : GPL-3.0 (see OptiScaler_GPL3_LICENSE.txt)

3. OpenNR OpenRR (0.1.8, opennr-rr.aco)
   Upstream: https://github.com/OpenNeuralRendering/OpenRR
   Permission / notice: see THEAUTOMATIC-PERMISSION.md

4. REFramework (reframework / dinput8.dll, MIT)
   Upstream: https://github.com/praydog/REFramework
   License : MIT (see REFramework-LICENSE.txt)
"@
[System.IO.File]::WriteAllText((Get-Destination 'Licenses\OpenNR\OpenNR_SOURCE.txt'), $openNrSourceText, (New-Object System.Text.UTF8Encoding($false)))
Copy-Item -LiteralPath (Join-Path $repo 'THIRD_PARTY_NOTICES.md') -Destination (Get-Destination 'Licenses\2RadeonNR-THIRD_PARTY_NOTICES.md')
Copy-Item -LiteralPath (Join-Path $repo 'LICENSE') -Destination (Get-Destination 'Licenses\2RadeonNR-LICENSE.txt')
$xefgLic = Join-Path $repo 'Licenses\dlssg-to-xefg-GPL3-LICENSE.txt'
if (Test-Path -LiteralPath $xefgLic -PathType Leaf) {
    Copy-Item -LiteralPath $xefgLic -Destination (Get-Destination 'Licenses\2RadeonNR-dlssg-to-xefg-GPL3-LICENSE.txt')
}
$patchDir = Join-Path (Split-Path -Parent $repo) '上游与参考\OptiScaler模型菜单补丁'
foreach ($patch in Get-ChildItem -LiteralPath $patchDir -Filter '*.patch' -File) {
    Copy-Item -LiteralPath $patch.FullName -Destination (Get-Destination ('Licenses\Vulkan-Host-Patches\' + $patch.Name))
}

$originDoc = @'
# 2RadeonNR 离线安装包文件来源目录说明

本安装包按组件来源将 `payload\` 严格划分为三个独立目录，并在安装时按游戏类型自动组合：

## 1. `payload\redotter\` —— 来源于 RedOtter（原 TheAutomatic，`E:\RedOtter`，版本 `2.3.0-alpha1`）
- **`host\`**：`OptiScaler.dll`（主线 `10.0.0-dev`）—— 用于**普通 DX12 游戏**（如赛博朋克 2077）以及**仅安装 OptiScaler**路线。
- **`optiini\`**：`OptiScaler.ini` —— RedOtter 配套默认配置文件。
- **`base\`**：`OptiScaler\` 下的 DX12 依赖库（`D3D12Core.dll`、`amd_fidelityfx_*_dx12.dll`、`dlssg_to_fsr3_amd_is_better.dll`、`libxell.dll`、`libxess*.dll`）。
- **`vkbase\`**：`OptiScaler\` 下的 Vulkan 依赖库（`amd_fidelityfx_*_vk.dll`）。
- **`optipatcher\`**：`OptiScaler\plugins\OptiPatcher.asi`（来自 `optiscaler/OptiPatcher`，GPL-3.0，安装器内可按需勾选；启用时自动配置 `LoadAsiPlugins=true` 以在支持游戏中解锁原生 DLSS/DLSS-FG 选项）。
- **`dxopenrr\`**：**普通 DX12 游戏完整安装附带的 OpenRR 组件**（ASI 插件形态）：
  - `OptiScaler\plugins\openrr-amd.asi`
  - `openrr-amd.ini`（默认启用并配合 `CoexistSplit = auto` 与 `2radeonnr.asi` 共存）
  - `openrr-amd\`（`aco\`、`shaders\`、`shaders-gfx11\`、`lang\` 与许可文件；`openrr-amd\nvngx_dlssd.dll` 需达到 `310.9.1+`，不随包内置，由安装器校验游戏目录或用户提供的 `nvngx_dlssd.dll` 后写入，不覆盖根目录原版）。
- **`modeltools\`**：`dlssnr_extract_model.exe`、`dlssnr-int4-weights.exe`、`CC_*_OPTIMIZED.delta`、`*.bin.sha256` 与 `CC_*_OPTIMIZED-ultra\` 量化配置（仅存放于安装包内，用于在安装跨卡 NR 时从用户提供的 `nvngx_dlssnr.dll` `310.8.0`/`310.9.16` 离线提取并生成所需 `.bin` 权重）。

## 2. `payload\opennr\` —— 来源于 OpenNR（`zmodelerlover/OpenNR-Installer`，`E:\opennr`）
- **`rehost\`**：`OptiScaler.dll`（`0.7.1-opennr` 分支）—— 专用于 **RE 引擎游戏**（如 `re9.exe`）。
- **`reoptiini\`**：`OptiScaler.ini`（`0.7.1-opennr` 配套模板，安装时自动配置 `Dx12Upscaler=opennr-rr`、`[OpenNR-RR] Enabled=true`、`[NR] Enabled=false`）。
- **`rebase\`**：`OptiScaler\` 下的 `0.7.1-opennr` 配套库（含 `amd_fidelityfx_denoiser_dx12.dll`、`amd_fidelityfx_vk.dll` 等）。
- **`reopenrr\`**：**RE 引擎专用 OpenRR 0.1.8 组件**：
  - `OpenNrRrRuntime.dll`
  - `experimental_lighting\`（`GatherCS.cso`、`ResolveCS.cso`）
  - `opennr-rr\`（`aco\`、`aco\gfx1200\openrr-d3d12-v1\`、`aco\gfx1201\openrr-d3d12-v1\`、`shaders\`、`shaders-aco\`、`shaders-gfx11\`）
  - 注：`nvngx_dlssd.dll`（需 `310.9.1+`）不随安装包内置，安装 OpenRR 前强制校验并由用户或游戏目录已有新版提供；若替换游戏原版，卸载时自动恢复。
- **`reframework_fw\`**：`dinput8.dll`（REFramework `1.5.9.1437-nightly-f9cb2ac`）与 `REFramework-LICENSE.txt`（若游戏目录已存在玩家自装的 `dinput8.dll` 则保留不覆盖）。

## 3. `payload\2radeonnr\` —— 来源于 2RadeonNR（作者：`kagennotsuki`，仓库：`https://github.com/kagennotsuki/2RadeonNR`）
- **`vkhost\`**：Vulkan 完整安装专用 `OptiScaler.dll`。
- **`vulkan\`**：`2radeonnr_vulkan_worker.dll`、`OptiScaler\plugins\2radeonnr_vk.asi` 与 `OptiScaler\amd_fidelityfx_upscaler_vk_2radeonnr.dll`。
- **`dx12\`**：`OptiScaler\plugins\2radeonnr.asi`（普通 DX12 插件）。
- **`reframework\`**：`reframework\plugins\2radeonnr.dll`（RE 引擎 REFramework 原生插件）。
- **`nr\` 与 `nrini\`**：`dlssnr_core.dll`、`dlssnr-amd.ini`、`xess_proxy.gpu.txt`、`dlssnr-amd\` 下的全套档位资产目录（含 `CC_SILVER_AARDWOLD_OPTIMIZED*`、`CC_SMALL_FP8_OPTIMIZED*`、`aco\`、`shaders\`、`lang\` 及 RDNA3 偏置文件）与 `LICENSE-DLSSNR-AMD.txt`（共享核心上游为 `mochizuki0323` `DLSSNR-AMD 0.1.0-hotfix`）。
- **副卡后置 XeFG 帧生成参考来源**：[`FakeMichau/dlssg-to-xefg`](https://github.com/FakeMichau/dlssg-to-xefg)（作者：`FakeMichau`，GNU GPL-3.0；运行时按需动态加载本地 `libxess_fg.dll`，包内不夹带专有运行库）。

## 4. `Licenses\` 与署名说明
- `Licenses\RedOtter\`：来源于 RedOtter（原 TheAutomatic，OptiScaler `10.0.0-dev` 与 DX12 `openrr-amd`）。
- `Licenses\OpenNR\`：来源于 OpenNR（`zmodelerlover/OpenNR-Installer`、`MatheusFerreiraS/OpenNR-OptiScaler 0.7.1-opennr` 与 `praydog` `REFramework`）。
- `Licenses\2RadeonNR-*` 与 `Licenses\Vulkan-Host-Patches\`：`2RadeonNR` 项目自身许可、`dlssg-to-xefg` GPL-3.0 许可全文与宿主补丁。
'@
[IO.File]::WriteAllText((Join-Path $out '来源目录说明.md'), $originDoc, [Text.UTF8Encoding]::new($false))

$excluded = Get-ChildItem -LiteralPath $out -Recurse -File | Where-Object {
    $_.Name -match '^nvngx_dlss(?:nr|d|g)?\.dll$' -or
    $_.Extension -in '.safetensors','.onnx','.pt' -or
    ($_.Extension -eq '.delta' -and $_.FullName -notlike '*\payload\redotter\modeltools\*') -or
    ($_.Extension -eq '.bin' -and $_.Name -match '^CC_')
}
if ($excluded) { throw ('Weight files leaked into archive: ' + ($excluded.Name -join ', ')) }
if ($Archive) {
    $archivePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Archive)
    if (Test-Path -LiteralPath $archivePath) { throw "Choose a new archive path: $archivePath" }
    [IO.Compression.ZipFile]::CreateFromDirectory($out, $archivePath, [IO.Compression.CompressionLevel]::Fastest, $false)
    Get-FileHash -LiteralPath $archivePath
}
"Staged $($files.Count) payload files in $out"
