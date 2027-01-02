param(
    [Parameter(Mandatory)][string]$BaseZip,
    [string]$BuildRoot,
    [Parameter(Mandatory)][string]$NvidiaRuntime,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$RuntimeAssets
)
$ErrorActionPreference='Stop'
$repo=Split-Path $PSScriptRoot -Parent
$out=$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
if (Test-Path -LiteralPath $out) { throw 'Choose a new output directory.' }
if (-not $RuntimeAssets) { $RuntimeAssets = Join-Path $repo 'out/core011-stage2-20261217/stage' }
$params = @($out, '--template', $BaseZip, '--nvidia', $NvidiaRuntime, '--assets', $RuntimeAssets)
if ($BuildRoot) { $params += @('--build', $BuildRoot) }
& python (Join-Path $repo 'scripts/installer_payload.py') @params
if ($LASTEXITCODE -ne 0) { throw 'Dual payload verification failed.' }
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

Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'App.config') -Destination "$exe.config" -Force
Copy-Item -LiteralPath (Join-Path $repo 'THIRD_PARTY_NOTICES.md') -Destination (Join-Path $out 'Licenses/2RadeonNR-THIRD_PARTY_NOTICES.md') -Force
Copy-Item -LiteralPath (Join-Path $repo 'LICENSE') -Destination (Join-Path $out 'Licenses/2RadeonNR-LICENSE.txt') -Force
foreach ($licFile in @('GPL-3.0.txt', 'TheAutomatic-Permission.md', 'DLSSNR-AMD-MIT-LICENSE.txt', 'ImGui-MIT-LICENSE.txt', 'MinHook-BSD2-LICENSE.txt', 'OptiScaler-Plugin-SDK-LICENSE.txt')) {
    $licSrc = Join-Path $repo ('Licenses/' + $licFile)
    if (Test-Path -LiteralPath $licSrc -PathType Leaf) { Copy-Item -LiteralPath $licSrc -Destination (Join-Path $out ('Licenses/' + $licFile)) -Force }
}
Copy-Item -LiteralPath (Join-Path $PSScriptRoot '使用帮助.txt') -Destination $out -Force
$forwarder=Join-Path $repo 'out\nvidia-nr\dx12-p1-test\2RadeonNR-NVIDIA-DX12-P1'
$sourceDir=Join-Path $out 'Sources\NvidiaForwarder'
[void][IO.Directory]::CreateDirectory($sourceDir)
Copy-Item -LiteralPath (Join-Path $forwarder 'upstream') -Destination $sourceDir -Recurse
Copy-Item -LiteralPath (Join-Path $forwarder 'build_forwarder.ps1') -Destination $sourceDir
$note=@'
# 2RadeonNR 双后端开发版 · 0.1.1 m4

运行同目录 2RadeonNR-Installer.exe，保留整个安装目录。见使用帮助.txt。NVIDIA 副卡后端为可选项，模型由用户提供。AMD 权重仍需准备。仅供开发验证，NVIDIA 实际画面、混合双卡互换、插帧及帧步调待验。

普通和 Vulkan 宿主沿用 v25 模板，普通 DX12 的光线重建使用 RedOtter 2.3.3 配套 OtterRR 2.0.1（OtterRR.ini、OtterRR 目录与 OptiScaler\plugins\OtterRR.asi），RE 使用 0.7.2-opennr 和 OpenRR 0.2.0，插件和资源按锁定清单验证，安装器取自当前本地源码。Sources/NvidiaForwarder 包含转发器源码、许可证及构建脚本。构建时校验 SF 310.9.16，包内不含模型。
'@
$origin=Join-Path $out '来源目录说明.md'
[IO.File]::WriteAllText((Join-Path $out '目录说明.md'),$note)
[IO.File]::WriteAllText($origin,$note+"`n`n## 以下为基础模板历史来源`n`n"+[IO.File]::ReadAllText($origin))
Write-Output "Staged verified dual backend: $out"
