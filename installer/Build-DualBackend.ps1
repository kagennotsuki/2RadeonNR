param(
    [Parameter(Mandatory)][string]$BaseZip,
    [Parameter(Mandatory)][string]$BuildRoot,
    [Parameter(Mandatory)][string]$NvidiaRuntime,
    [Parameter(Mandatory)][string]$OutputDirectory
)
$ErrorActionPreference='Stop'
$repo=Split-Path $PSScriptRoot -Parent
$out=$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
if (Test-Path -LiteralPath $out) { throw 'Choose a new output directory.' }
if ((Get-FileHash -LiteralPath $BaseZip).Hash -ne '387B85A6EBB824D06380E0448367BDCCC950E33692AAB62A0F2FB60683E3FEFC') {
    throw 'Expected verified 2026.12.12 v25 all-routes installer with the 12.13 GPU fix.'
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::ExtractToDirectory((Resolve-Path -LiteralPath $BaseZip).Path,$out)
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

$manifest=Join-Path $out 'payload.json'
$pkg=Get-Content -LiteralPath $manifest -Encoding UTF8 -Raw | ConvertFrom-Json
$plugins=@{
    'OptiScaler\plugins\2radeonnr.asi'='2radeonnr_asi\2radeonnr.asi'
    'reframework\plugins\2radeonnr.dll'='2radeonnr_asi\2radeonnr.dll'
    '2radeonnr_vulkan_worker.dll'='vulkan_worker\2radeonnr_vulkan_worker.dll'
    'OptiScaler\plugins\2radeonnr_vk.asi'='vulkan_provider\2radeonnr_vk.asi'
}
foreach($key in @($plugins.Keys)+@('xess_proxy.gpu.txt')){
    $row=@($pkg.Files | Where-Object Target -eq $key)
    if($row.Count -ne 1){throw "Expected one payload: $key"}
    $file=$row[0]
    $source=if($plugins.ContainsKey($key)){Join-Path $BuildRoot $plugins[$key]}else{Join-Path $repo "configs\$key"}
    Copy-Item -LiteralPath $source -Destination (Join-Path $out $file.Source) -Force
    $file.Hash=(Get-FileHash -LiteralPath $source).Hash
    $pkg.Legacy.$key=@($pkg.Legacy.$key)+@($file.Hash)
}
$extra=@{
    '2radeonnr.backend.ini'=(Join-Path $repo 'configs\2radeonnr.backend.ini')
    '2radeonnr-nvidia\nvngx_dlssnr.dll'=(Join-Path $NvidiaRuntime 'nvngx_dlssnr.dll')
    '2radeonnr-nvidia\nvngx.dll_dlssnr.dll'=(Join-Path $NvidiaRuntime 'nvngx.dll_dlssnr.dll')
}
foreach($key in $extra.Keys){
    $src=$extra[$key]
    $hash=(Get-FileHash -LiteralPath $src).Hash
    if($key.EndsWith('\nvngx_dlssnr.dll') -and $hash -ne 'CDFA6C1EC784867182164C7836F324F087B5C9F374D0C9FE46F54999FEABF3ED'){throw 'Unexpected SF model'}
    if($key.EndsWith('\nvngx.dll_dlssnr.dll') -and $hash -ne '73FF07CF2A7E42A551F1654B0FDB2AD2513D8434337C9E5A44A8EBBE0F48CE81'){throw 'Unexpected forwarder'}
    $relative="payload\2radeonnr\nr\$key"
    $target=Join-Path $out $relative
    [void][IO.Directory]::CreateDirectory((Split-Path $target -Parent))
    Copy-Item -LiteralPath $src -Destination $target
    $pkg.Files+=@([pscustomobject]@{Source=$relative;Target=$key;Hash=$hash;Group='nr'})
    $pkg.Legacy | Add-Member -MemberType NoteProperty -Name $key -Value @($hash)
}
$pkg.Version='2RadeonNR 2026.12.13 Dual Backend DEV'
[IO.File]::WriteAllText($manifest,($pkg|ConvertTo-Json -Depth 7 -Compress),[Text.UTF8Encoding]::new($false))
Copy-Item -LiteralPath (Join-Path $PSScriptRoot '使用帮助.txt') -Destination $out -Force
$forwarder=Join-Path $repo 'out\nvidia-nr\dx12-p1-test\2RadeonNR-NVIDIA-DX12-P1'
$sourceDir=Join-Path $out 'Sources\NvidiaForwarder'
[void][IO.Directory]::CreateDirectory($sourceDir)
Copy-Item -LiteralPath (Join-Path $forwarder 'upstream') -Destination $sourceDir -Recurse
Copy-Item -LiteralPath (Join-Path $forwarder 'build_forwarder.ps1') -Destination $sourceDir
$note=@'
# 2RadeonNR 双后端开发版 · 2026-12-13

运行同目录 2RadeonNR-Installer.exe，保留整个安装目录。见使用帮助.txt。默认 Auto，旧手动绑定会保留。AMD 权重仍需准备。仅供开发验证，NVIDIA 实际画面、混合双卡互换、插帧及帧步调待验。

宿主和基础依赖沿用 v25 模板，插件与安装器取自当前本地开发源码。Sources/NvidiaForwarder 包含转发器源码、许可证及构建脚本。NVIDIA 模型使用 SF 310.9.16。
'@
$origin=Join-Path $out '来源目录说明.md'
[IO.File]::WriteAllText((Join-Path $out '目录说明.md'),$note)
[IO.File]::WriteAllText($origin,$note+"`n`n## 以下为基础模板历史来源`n`n"+[IO.File]::ReadAllText($origin))
Write-Output "Staged $($pkg.Files.Count) files: $out"
