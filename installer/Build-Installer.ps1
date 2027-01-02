param(
    [string]$UpstreamZip,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$RedOtterDir = 'E:\RedOtter',
    [string]$OpenNrCache = 'E:\opennr\数据文件夹\cache',
    [string]$TwoRadeonNrBuild,
    [string]$VulkanProvider,
    [string]$VulkanHost,
    [string]$RuntimeAssets,
    [string]$Archive,
    [string]$BaseZip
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
if (-not $BaseZip) {
    $BaseZip = Join-Path $repo 'out/release-20261212-gpu-fix-20261213/2RadeonNR-v2026.12.12-pre.1-v25-All-Routes.zip'
}
if ((Get-FileHash -LiteralPath $BaseZip).Hash -ne '387B85A6EBB824D06380E0448367BDCCC950E33692AAB62A0F2FB60683E3FEFC') {
    throw 'Unexpected v25 host template.'
}
if (-not $RuntimeAssets) { $RuntimeAssets = Join-Path $repo 'out/core011-stage2-20261217/stage' }
if (-not $UpstreamZip) {
    $defaultZip = Join-Path (Split-Path -Parent $repo) '上游与参考\参考发布包\TheAutomatic-v2.1.0\OptiScaler-NR-Win-2.1.0.zip'
    if (Test-Path -LiteralPath $defaultZip -PathType Leaf) { $UpstreamZip = $defaultZip }
}
if (-not (Test-Path -LiteralPath $RedOtterDir -PathType Container)) { throw "RedOtter directory not found: $RedOtterDir" }
if (-not (Test-Path -LiteralPath $OpenNrCache -PathType Container)) { throw "OpenNR cache directory not found: $OpenNrCache" }

$reFrameworkDir = Get-ChildItem -LiteralPath (Join-Path $OpenNrCache 'reframework-re9') -Directory | Select-Object -First 1 -ExpandProperty FullName
$reFrameworkLicDir = Get-ChildItem -LiteralPath (Join-Path $OpenNrCache 'reframework') -Directory | Select-Object -First 1 -ExpandProperty FullName
if (-not $reFrameworkDir -or -not $reFrameworkLicDir) { throw "OpenNR REFramework cache not found under $OpenNrCache" }

$out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
if (-not $VulkanHost) { $VulkanHost = Join-Path $repo 'out/vulkan-decouple-20261220/host-v2/OptiScaler.dll' }
$hostHash = 'E9185160D00BDB3F027A74AF6B00C07C5BD605A7E692DC8AEEC6C587C4F7ADCF'
if ($VulkanHost -and (Get-FileHash -LiteralPath $VulkanHost).Hash -ne $hostHash) { throw 'Vulkan host build hash mismatch.' }
if (Test-Path -LiteralPath $out) { throw "Choose a new output directory: $out" }

$vswhere = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'Microsoft Visual Studio/Installer/vswhere.exe'
$csc = & $vswhere -latest -products '*' -find 'MSBuild\Current\Bin\Roslyn\csc.exe' | Select-Object -First 1
if (-not $csc) { throw 'Visual Studio Roslyn compiler not found.' }
$framework = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319'
$references = @('System.dll', 'System.Core.dll', 'System.Drawing.dll', 'System.Management.dll',
    'System.IO.Compression.dll', 'System.IO.Compression.FileSystem.dll', 'System.Web.Extensions.dll', 'System.Windows.Forms.dll') | ForEach-Object { '/r:' + (Join-Path $framework $_) }

[void][IO.Directory]::CreateDirectory($out)
$exe = Join-Path $out '2RadeonNR-Installer.exe'
$sourceFiles = Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.cs' -File | ForEach-Object FullName
$compilerOptions = @('/nologo','/target:winexe','/platform:x64','/langversion:7.3','/optimize+','/codepage:65001',
    "/resource:$PSScriptRoot\payload-lock.json,PayloadLock", '/warnaserror+', "/win32manifest:$PSScriptRoot\app.manifest", "/out:$exe")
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
# Stock cache hosts lack the project's frame-limit and Vulkan patches.
function Add-VerifiedHost([string]$Origin, [string]$Group) {
    $name = "payload\$Origin\$Group\OptiScaler.dll"
    $destination = Get-Destination $name
    $zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $BaseZip).Path)
    try {
        $entry = $zip.GetEntry($name.Replace('\','/'))
        if (-not $entry) { throw "Missing template host: $name" }
        [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $destination)
    } finally { $zip.Dispose() }
    Register-Payload $name 'OptiScaler.dll' $Group $destination
}
Add-VerifiedHost 'redotter' 'host'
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
#    用于 RE 引擎游戏 (re9.exe) 的 OptiScaler 0.7.2-opennr + OpenRR 0.2.0 + REFramework
# ==============================================================================
Add-Local (Join-Path $reFrameworkDir 'reframework\dinput8.dll') 'dinput8.dll' 'reframework_fw' 'opennr'
Add-Local (Join-Path $reFrameworkLicDir 'reframework\LICENSE.txt') 'REFramework-LICENSE.txt' 'reframework_fw' 'opennr'

# ==============================================================================
# 3. 2RadeonNR (本项目跨卡 NR 运行时与插件) -> payload\2radeonnr\
# ==============================================================================
if ($VulkanHost) { Add-Local $VulkanHost 'OptiScaler.dll' 'vkhost' '2radeonnr' }
else { Add-VerifiedHost '2radeonnr' 'vkhost' }
Add-Local $coreDll 'dlssnr_core.dll' 'nr' '2radeonnr'
Add-Local $dx12Asi 'OptiScaler\plugins\2radeonnr.asi' 'dx12' '2radeonnr'
Add-Local $reDll 'reframework\plugins\2radeonnr.dll' 'reframework' '2radeonnr'
Add-Local $vkWorkerDll '2radeonnr_vulkan_worker.dll' 'vulkan' '2radeonnr'
Add-Local $VulkanProvider 'OptiScaler\plugins\2radeonnr_vk.asi' 'vulkan' '2radeonnr'
Add-Local (Join-Path $repo 'configs\dlssnr-amd.ini') 'dlssnr-amd.ini' 'nrini' '2radeonnr'
Add-Local (Join-Path $repo 'configs\xess_proxy.gpu.txt') 'xess_proxy.gpu.txt' 'nr' '2radeonnr'
$license = Join-Path $RuntimeAssets 'LICENSE-DLSSNR-AMD.txt'
if (-not (Test-Path -LiteralPath $license)) { $license = Join-Path $repo 'out/dlssnr-010-migration/assets/LICENSE-DLSSNR-AMD.txt' }
Add-Local $license 'LICENSE-DLSSNR-AMD.txt' 'nr' '2radeonnr'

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
# Only pinned historical components may be adopted. Never trust arbitrary out/ files.
$legacyValues = @{}
foreach ($key in $legacy.Keys) { $legacyValues[$key] = @($legacy[$key] | Sort-Object) }
$payload = [ordered]@{ Version = '2RadeonNR · 0.1.1 m4 · RedOtter + OpenNR'; Files = $files.ToArray(); Legacy = $legacyValues }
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

2. OpenNR-OptiScaler (0.7.2-opennr, GPL-3.0)
   Upstream: https://github.com/MatheusFerreiraS/OpenNR-OptiScaler
   License : GPL-3.0 (see OptiScaler_GPL3_LICENSE.txt)

3. OpenRR (upstream 0.2.0: GPL-3.0-or-later per upstream README; 0.1.0-0.1.7 MIT)
   Upstream: https://github.com/OpenNeuralRendering/OpenRR
   License / notice: see upstream LICENSE and the RedOtter packaged OpenRR notice files; also see THIRD_PARTY_NOTICES.md Section 7

4. REFramework (reframework / dinput8.dll, MIT)
   Upstream: https://github.com/praydog/REFramework
   License : MIT (see REFramework-LICENSE.txt)
"@
[System.IO.File]::WriteAllText((Get-Destination 'Licenses\OpenNR\OpenNR_SOURCE.txt'), $openNrSourceText, (New-Object System.Text.UTF8Encoding($false)))
Copy-Item -LiteralPath (Join-Path $repo 'THIRD_PARTY_NOTICES.md') -Destination (Get-Destination 'Licenses\2RadeonNR-THIRD_PARTY_NOTICES.md')
Copy-Item -LiteralPath (Join-Path $repo 'LICENSE') -Destination (Get-Destination 'Licenses\2RadeonNR-LICENSE.txt')
Copy-Item -LiteralPath (Join-Path $repo 'LICENSE') -Destination (Get-Destination 'Licenses\GPL-3.0.txt')
# 原始聊天截图由维护者私密离线留存，不复制进发布包；包内附文字版许可说明与原话摘录。
$permDoc = Join-Path $repo 'Licenses\TheAutomatic-Permission.md'
if (Test-Path -LiteralPath $permDoc -PathType Leaf) {
    Copy-Item -LiteralPath $permDoc -Destination (Get-Destination 'Licenses\TheAutomatic-Permission.md')
}
foreach ($thirdPartyLic in @('DLSSNR-AMD-MIT-LICENSE.txt', 'ImGui-MIT-LICENSE.txt', 'MinHook-BSD2-LICENSE.txt', 'OptiScaler-Plugin-SDK-LICENSE.txt')) {
    $tpPath = Join-Path $repo ('Licenses\' + $thirdPartyLic)
    if (Test-Path -LiteralPath $tpPath -PathType Leaf) {
        Copy-Item -LiteralPath $tpPath -Destination (Get-Destination ('Licenses\' + $thirdPartyLic))
    }
}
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

普通、RE 和 Vulkan 三个宿主使用已校验的 v25 版本，保留项目限帧与菜单补丁。下列来源为各组的原始上游。

本安装包按组件来源将 `payload\` 严格划分为三个独立目录，并在安装时按游戏类型自动组合：

## 1. `payload\redotter\` —— 来源于 RedOtter（原 TheAutomatic，`E:\RedOtter`，版本 `2.3.0-alpha1`）
- **`host\`**：`OptiScaler.dll`（主线 `10.0.0-dev`）—— 用于**普通 DX12 游戏**（如赛博朋克 2077）以及**仅安装 OptiScaler**路线。
- **`optiini\`**：`OptiScaler.ini` —— RedOtter 配套默认配置文件。
- **`base\`**：`OptiScaler\` 下的 DX12 依赖库（`D3D12Core.dll`、`amd_fidelityfx_*_dx12.dll`、`dlssg_to_fsr3_amd_is_better.dll`、`libxell.dll`、`libxess*.dll`；其中 `dlssg_to_fsr3_amd_is_better.dll` 源自 Nukem9/dlssg-to-fsr3，GPL-3.0 独立运行库）。
- **`vkbase\`**：`OptiScaler\` 下的 Vulkan 依赖库（`amd_fidelityfx_*_vk.dll`）。
- **`optipatcher\`**：`OptiScaler\plugins\OptiPatcher.asi`（来自 `optiscaler/OptiPatcher`，GPL-3.0，安装器内可按需勾选；启用时自动配置 `LoadAsiPlugins=true` 以在支持游戏中解锁原生 DLSS/DLSS-FG 选项）。
- **`dxopenrr\`**：**普通 DX12 游戏使用 RedOtter 2.3.3 配套 OtterRR 2.0.1 组件**（ASI 插件形态）：
  - `OptiScaler\plugins\OtterRR.asi`
  - `OtterRR.ini`（默认启用并配合 `CoexistSplit = auto` 与 `2radeonnr.asi` 共存）
  - `OtterRR\`（`aco\`、`shaders\`、`shaders-gfx11\`、`lang\` 与许可文件；`OtterRR\nvngx_dlssd.dll` 需达到 `310.9.1 / 310.9.16`，不随包内置，由安装器校验游戏目录或用户提供的 `nvngx_dlssd.dll` 后写入，不覆盖根目录原版）。
- **`modeltools\`**：`dlssnr_extract_model.exe`、`dlssnr-int4-weights.exe`、`CC_*_OPTIMIZED.delta`、`*.bin.sha256` 与 `CC_*_OPTIMIZED-ultra\` 量化配置（仅存放于安装包内，用于在安装跨卡 NR 时从用户提供的 `nvngx_dlssnr.dll` `310.8.0`/`310.9.16` 离线提取并生成所需 `.bin` 权重）。

## 2. `payload\opennr\` —— 来源于 OpenNR（`zmodelerlover/OpenNR-Installer`，`E:\opennr`）
- **`rehost\`**：`OptiScaler.dll`（`0.7.2-opennr` 分支）—— 专用于 **RE 引擎游戏**（如 `re9.exe`）。
- **`reoptiini\`**：`OptiScaler.ini`（`0.7.2-opennr` 配套模板，安装时自动配置 `Dx12Upscaler=opennr-rr`、`[OpenNR-RR] Enabled=true`、`[DlssNr] Enabled=false`）。
- **`rebase\`**：`OptiScaler\` 下的 `0.7.2-opennr` 配套库（含 `amd_fidelityfx_denoiser_dx12.dll`、`amd_fidelityfx_vk.dll` 等）。
- **`reopenrr\`**：**RE 引擎专用 OpenRR 0.2.0 组件**：
  - `OpenNrRrRuntime.dll`
  - `experimental_lighting\`（`GatherCS.cso`、`ResolveCS.cso`）
  - `opennr-rr\`（`aco\`、`aco\gfx1200\openrr-d3d12-v1\`、`aco\gfx1201\openrr-d3d12-v1\`、`shaders\`、`shaders-aco\`、`shaders-gfx11\`）
  - 注：`nvngx_dlssd.dll`（310.7.128、310.9.0 或 310.9.1）不随安装包内置，安装 OpenRR 前强制校验并由用户或游戏目录已有新版提供；若替换游戏原版，卸载时自动恢复。
- **`reframework_fw\`**：`dinput8.dll`（REFramework `1.5.9.1437-nightly-f9cb2ac`）与 `REFramework-LICENSE.txt`（若游戏目录已存在玩家自装的 `dinput8.dll` 则保留不覆盖）。

## 3. `payload\2radeonnr\` —— 来源于 2RadeonNR（作者：`kagennotsuki`，仓库：`https://github.com/kagennotsuki/2RadeonNR`）
- **`vkhost\`**：Vulkan 完整安装专用 `OptiScaler.dll`。
- **`vulkan\`**：`2radeonnr_vulkan_worker.dll` 与 `OptiScaler\plugins\2radeonnr_vk.asi`。
- **`dx12\`**：`OptiScaler\plugins\2radeonnr.asi`（普通 DX12 插件）。
- **`reframework\`**：`reframework\plugins\2radeonnr.dll`（RE 引擎 REFramework 原生插件）。
- **`nr\` 与 `nrini\`**：`dlssnr_core.dll`、`dlssnr-amd.ini`、`xess_proxy.gpu.txt`、`dlssnr-amd\` 下的全套档位资产目录（含 `CC_SILVER_AARDWOLD_OPTIMIZED*`、`CC_SMALL_FP8_OPTIMIZED*`、`aco\`、`shaders\`、`lang\` 及 RDNA3 偏置文件）与 `LICENSE-DLSSNR-AMD.txt`（共享核心上游为 `mochizuki0323` MIT 基线 + TheAutomatic m9/m4 修改，后两部分按特别许可纳入 GPL-3.0 组合，见 `Licenses\TheAutomatic-Permission.md`）。
- **副卡后置 XeFG 帧生成参考来源**：[`FakeMichau/dlssg-to-xefg`](https://github.com/FakeMichau/dlssg-to-xefg)（作者：`FakeMichau`，GNU GPL-3.0；运行时按需动态加载本地 `libxess_fg.dll`，包内不夹带专有运行库）。

## 4. `Licenses\` 与署名说明
- `Licenses\2RadeonNR-LICENSE.txt` 与 `Licenses\GPL-3.0.txt`：GNU GPL-3.0 许可全文。2RadeonNR 主插件、副卡 worker、RE 插件与本安装器代码、修改版 OptiScaler 宿主补丁及二进制按 GPL-3.0 授权，包含 `dlssg-to-xefg`/`XeFGPacing` GPL-3.0 代码的二进制整体按 GPL-3.0 分发。
- `Licenses\TheAutomatic-Permission.md`：TheAutomatic 对指定代码部分的特别许可留档说明（对话原话摘录与私密离线截图 SHA-256；截图原件由维护者私密留存，不随包分发，核验时可提供）。未纳入重许可的未修改独立 PolyForm 组件仍按其原许可提供。
- `Licenses\RedOtter\`：RedOtter（TheAutomatic）原包许可与声明。未修改的独立 PolyForm 组件（如独立 `OtterRR.asi`、参数预设包、上游列为 PolyForm 的资源）按 PolyForm Noncommercial 1.0.0 提供并附完整 `Required Notice:`；按 GPL-3.0 第 5 条独立聚合理解，这些条款不限制同包 GPL-3.0 组件接收者的权利。
- `Licenses\` 下的 `*-MIT-LICENSE.txt`、`MinHook-BSD2-LICENSE.txt`、`OptiScaler-Plugin-SDK-LICENSE.txt`：对应 MIT / BSD 组件许可副本；Intel XeSS 等专有运行库遵循各自 Intel 许可（见 `Licenses\RedOtter\XeSS_LICENSE.txt`）。`dlssg_to_fsr3_amd_is_better.dll` 为 GPL-3.0 组件，来源为 Nukem9/dlssg-to-fsr3。
- `Licenses\Vulkan-Host-Patches\` 与 `Sources\`：GPL-3.0 宿主补丁与随包对应源码（Corresponding Source）材料；发布时须保证其对应实际编译二进制的提交、完整补丁集与构建脚本。
'@
[IO.File]::WriteAllText((Join-Path $out '来源目录说明.md'), $originDoc, [Text.UTF8Encoding]::new($false))

$excluded = Get-ChildItem -LiteralPath $out -Recurse -File | Where-Object {
    $_.Name -match '^nvngx_dlss(?:nr|d|g)?\.dll$' -or
    $_.Extension -in '.safetensors','.onnx','.pt' -or
    ($_.Extension -eq '.delta' -and $_.FullName -notlike '*\payload\redotter\modeltools\*') -or
    ($_.Extension -eq '.bin' -and $_.Name -match '^CC_')
}
if ($excluded) { throw ('Weight files leaked into archive: ' + ($excluded.Name -join ', ')) }
& python (Join-Path $repo 'scripts/installer_payload.py') $out
if ($LASTEXITCODE -ne 0) { throw 'Base payload verification failed.' }
if ($Archive) {
    $archivePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Archive)
    if (Test-Path -LiteralPath $archivePath) { throw "Choose a new archive path: $archivePath" }
    [IO.Compression.ZipFile]::CreateFromDirectory($out, $archivePath, [IO.Compression.CompressionLevel]::Fastest, $false)
    Get-FileHash -LiteralPath $archivePath
}
"Staged verified payload in $out"
