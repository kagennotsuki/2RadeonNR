@echo off
chcp 65001 >nul
setlocal
set "MERGE_SCRIPT_SELF=%~f0"
set "MERGE_WORK_DIR=%~dp0"
set "MERGE_ARGS=%~1"
powershell -NoProfile -Command "$raw=[IO.File]::ReadAllText($env:MERGE_SCRIPT_SELF,[Text.UTF8Encoding]::new($false)); $m='#===PS_'+'START==='; $i=$raw.IndexOf($m); if($i -lt 0){throw 'Script marker missing'}; & ([ScriptBlock]::Create($raw.Substring($i)))"
exit /b %ERRORLEVEL%

#===PS_START===
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
try {
    [AppContext]::SetSwitch('Switch.System.IO.UseLegacyPathHandling', $false)
    [AppContext]::SetSwitch('Switch.System.IO.BlockLongPaths', $false)
} catch {}
$Host.UI.RawUI.WindowTitle = '2RadeonNR 一键整合解压工具'
Add-Type -AssemblyName System.IO.Compression.FileSystem

$argLine = [string]$env:MERGE_ARGS
$Auto = ($argLine -match '(?i)(^|\s)(-Auto|--auto)(\s|$)')

$workDir = [IO.Path]::GetFullPath($env:MERGE_WORK_DIR)
$outDir  = Join-Path $workDir '2RadeonNR-安装包'

function Write-Banner {
    if (-not $Auto) { Clear-Host }
    Write-Host '======================================================================' -ForegroundColor Cyan
    Write-Host '              2RadeonNR 跨卡神经渲染 · 一键整合解压工具' -ForegroundColor Cyan
    Write-Host '======================================================================' -ForegroundColor Cyan
    Write-Host ''
    Write-Host '【使用前必看 · 3 步搞定，不需要自己手动解压任何压缩包！】' -ForegroundColor Yellow
    Write-Host ''
    Write-Host '  1. 请把你下载好的【压缩包（.zip）】全部放到下面这个文件夹里' -ForegroundColor White
    Write-Host '     （也就是和本脚本放在一起）：' -ForegroundColor Gray
    Write-Host "     >>>  $workDir" -ForegroundColor Green
    Write-Host ''
    Write-Host '  2. 需要放哪些压缩包？（按你玩的游戏选择即可）' -ForegroundColor White
    Write-Host '     [必放] 0号-程序核心包   （含安装器与最新插件，以后更新通常只换它）' -ForegroundColor Cyan
    Write-Host '     [必放] 1号-公共基础底包 （公共着色器与工具，底包更新时才需重下）' -ForegroundColor Cyan
    Write-Host '     [二选一或全放]：' -ForegroundColor White
    Write-Host '       · 玩普通 DX12 / Vulkan / DX11 游戏（如 2077、终末地、控制等）→ 再放 2号底包' -ForegroundColor Gray
    Write-Host '       · 玩 RE 引擎游戏（如生化危机等）                       → 再放 3号底包' -ForegroundColor Gray
    Write-Host ''
    Write-Host '  3. 放好后，本工具会自动校验版本、按正确顺序合并到【2RadeonNR-安装包】文件夹，' -ForegroundColor White
    Write-Host '     按回车打开安装器。以后可在安装器中点击「热更新」，按发布说明选择更新包。' -ForegroundColor White
    Write-Host '----------------------------------------------------------------------' -ForegroundColor DarkGray
}

function Get-ZipMeta($zipPath) {
    $z = $null
    try {
        $z = [IO.Compression.ZipFile]::OpenRead($zipPath)
        $e0 = $z.GetEntry('part_manifest.json')
        if ($e0) {
            $sr = New-Object IO.StreamReader($e0.Open(), [Text.UTF8Encoding]::new($false))
            $j = $sr.ReadToEnd() | ConvertFrom-Json
            $sr.Close()
            return [PSCustomObject]@{
                Part = 0
                Path = $zipPath
                Name = [IO.Path]::GetFileName($zipPath)
                Version = [string]$j.AppVersion
                VersionCode = [int]$j.AppVersionCode
                MinBase1 = [string]$j.MinBaseVersion.'1'
                MinBase2 = [string]$j.MinBaseVersion.'2'
                MinBase3 = [string]$j.MinBaseVersion.'3'
                LastWrite = (Get-Item -LiteralPath $zipPath).LastWriteTimeUtc
            }
        }
        foreach ($partId in 1, 2, 3) {
            $eb = $z.GetEntry("base_info_part$partId.json")
            if ($eb) {
                $sr = New-Object IO.StreamReader($eb.Open(), [Text.UTF8Encoding]::new($false))
                $j = $sr.ReadToEnd() | ConvertFrom-Json
                $sr.Close()
                return [PSCustomObject]@{
                    Part = $partId
                    Path = $zipPath
                    Name = [IO.Path]::GetFileName($zipPath)
                    Version = [string]$j.BaseVersion
                    VersionCode = 0
                    LastWrite = (Get-Item -LiteralPath $zipPath).LastWriteTimeUtc
                }
            }
        }
        return $null
    } catch {
        return [PSCustomObject]@{
            Part = -1
            Path = $zipPath
            Name = [IO.Path]::GetFileName($zipPath)
            Error = $_.Exception.Message
        }
    } finally {
        if ($z) { $z.Dispose() }
    }
}

function Compare-VerStr($cur, $minReq) {
    if (-not $minReq) { return 0 }
    if (-not $cur) { return -1 }
    return ([version]($cur+'.0')).CompareTo([version]($minReq+'.0'))
}

function To-LongPath([string]$p) {
    if (-not $p) { return $p }
    if ($p.StartsWith('\\?\')) { return $p }
    $full = [IO.Path]::GetFullPath($p)
    if ($full.Length -lt 240) { return $full }
    if ($full.StartsWith('\\')) { return '\\?\UNC\' + $full.Substring(2) }
    return '\\?\' + $full
}

function Expand-CheckedPart($zipPath, $stage, $index) {
    $z = [IO.Compression.ZipFile]::OpenRead((To-LongPath $zipPath))
    try {
        $expected = @{}
        foreach ($property in $manifest.Parts."$index".PSObject.Properties) {
            $expected[$property.Name] = $property.Value
        }
        if ($index -eq 0) { $expected['part_manifest.json'] = $null }
        foreach ($entry in $z.Entries) {
            $name = $entry.FullName
            if (!$entry.Name) { continue }
            if (!$expected.ContainsKey($name) -or $name -match '[\\:~]|(^|/)(\.{1,2}|)(/|$)|[. ](/|$)' -or $entry.Length -gt 1GB) {
                throw "分包中存在未知、重复或无效条目 $name"
            }
            $dst = [IO.Path]::GetFullPath([IO.Path]::Combine($stage,$name))
            if (!$dst.StartsWith($stage+'\',[StringComparison]::OrdinalIgnoreCase)) { throw "非法路径 $name" }
            [IO.Directory]::CreateDirectory((To-LongPath ([IO.Path]::GetDirectoryName($dst)))) | Out-Null
            # Never publish incomplete or unverified files. Same-directory rename is atomic.
            $pending = $dst + '.partial'
            $target = To-LongPath $pending
            for ($attempt = 1; $attempt -le 5; $attempt++) {
                try {
                    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $false)
                    break
                } catch {
                    $cause = $_.Exception.GetBaseException()
                    $code = $cause.HResult -band 65535
                    if ($code -notin 5,32,33 -or [IO.File]::Exists($target) -or $attempt -eq 5) {
                        throw "解压 $index 号包失败，文件 $name（第 $attempt 次，错误 $code）。$($cause.Message) 请检查目标文件夹写入权限、文件占用及安全软件拦截记录。"
                    }
                    Write-Host "  写入暂时受阻（错误 $code），正在重试 $name [$attempt/4]" -ForegroundColor Yellow
                    Start-Sleep -Milliseconds (300 * $attempt)
                }
            }
            if ($expected[$name] -and (Get-ArchiveDigest $pending) -ne $expected[$name]) { throw "文件校验失败 $name" }
            [IO.File]::Move($target, (To-LongPath $dst))
            $expected.Remove($name)
        }
        if ($expected.Count -ne 0) { throw "分包文件缺失 $index" }
    } finally { $z.Dispose() }
}

function Assert-InstallerClosed {
    $target = [IO.Path]::GetFullPath((Join-Path $outDir '2RadeonNR-Installer.exe'))
    foreach ($proc in (Get-Process -Name '2RadeonNR-Installer' -ErrorAction SilentlyContinue)) {
        if ($proc.Path -eq $target) { throw "请退出目标目录中的安装器后再整合：$target" }
    }
}

function Get-ArchiveDigest([string]$file) {
    $stream = [IO.File]::OpenRead((To-LongPath $file))
    try {
        $sha = [Security.Cryptography.SHA256]::Create()
        try { return [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
        finally { $sha.Dispose() }
    } finally { $stream.Dispose() }
}

while ($true) {
    Write-Banner
    Write-Host "正在扫描当前文件夹中的压缩包..." -ForegroundColor Cyan

    $zips = Get-ChildItem -LiteralPath $workDir -Filter '*.zip' -File -ErrorAction SilentlyContinue
    $byPart = @{ 0 = @(); 1 = @(); 2 = @(); 3 = @() }
    $corrupt = @()

    foreach ($zf in $zips) {
        $meta = Get-ZipMeta $zf.FullName
        if (-not $meta) { continue }
        if ($meta.Part -eq -1) {
            $corrupt += $meta
        } elseif ($byPart.ContainsKey($meta.Part)) {
            $byPart[$meta.Part] += $meta
        }
    }

    # Pick newest version for each part
    $chosen = @{}
    $ignored = @()
    foreach ($partId in 0, 1, 2, 3) {
        $list = $byPart[$partId]
        if ($list.Count -gt 0) {
            if ($partId -eq 0) {
                $sorted = $list | Sort-Object -Property @{Expression='VersionCode';Descending=$true}, @{Expression='LastWrite';Descending=$true}
            } else {
                $sorted = $list | Sort-Object -Property @{Expression={[version]($_.Version+'.0')};Descending=$true}, @{Expression='LastWrite';Descending=$true}
            }
            $chosen[$partId] = $sorted[0]
            if ($sorted.Count -gt 1) {
                for ($k = 1; $k -lt $sorted.Count; $k++) {
                    $ignored += $sorted[$k]
                }
            }
        }
    }

    Write-Host ''
    Write-Host '【扫描结果】' -ForegroundColor Yellow
    $labels = @{
        0 = '0号-程序核心包（必放）    '
        1 = '1号-公共基础底包（必放）  '
        2 = '2号-DX12/Vulkan/DX11底包（按需）'
        3 = '3号-RE引擎底包（按需）    '
    }

    $blockingErrors = @()

    foreach ($partId in 0, 1, 2, 3) {
        if ($chosen.ContainsKey($partId)) {
            $c = $chosen[$partId]
            $needMin = $null
            if ($partId -ge 1 -and $chosen.ContainsKey(0)) {
                $p0 = $chosen[0]
                if ($partId -eq 1) { $needMin = $p0.MinBase1 }
                elseif ($partId -eq 2) { $needMin = $p0.MinBase2 }
                elseif ($partId -eq 3) { $needMin = $p0.MinBase3 }
            }
            if ($needMin -and (Compare-VerStr $c.Version $needMin) -lt 0) {
                Write-Host "  [底包过旧!] $($labels[$partId]) : $($c.Name)（当前 $($c.Version)，新版要求 >= $needMin）" -ForegroundColor Red
                $blockingErrors += "【$($partId)号底包】版本过旧（当前 $($c.Version)），本版 0号程序包 要求 >= $needMin，请下载新版 $($partId)号底包放到本文件夹！"
            } else {
                Write-Host "  [已找到]    $($labels[$partId]) : $($c.Name)（版本 $($c.Version)）" -ForegroundColor Green
            }
        } else {
            if ($partId -eq 0 -or $partId -eq 1) {
                Write-Host "  [缺少必选!] $($labels[$partId]) : 未在当前文件夹找到" -ForegroundColor Red
                $blockingErrors += "缺少必选的【$($partId)号包】！"
            } else {
                Write-Host "  [未放置]    $($labels[$partId]) : 未找到（如不玩对应类型游戏可忽略）" -ForegroundColor DarkGray
            }
        }
    }

    if ($chosen.ContainsKey(0) -and $chosen.ContainsKey(1) -and (-not $chosen.ContainsKey(2)) -and (-not $chosen.ContainsKey(3))) {
        $blockingErrors += '【2号-DX12/Vulkan/DX11底包】和【3号-RE引擎底包】至少需要放一个！'
    }

    if ($ignored.Count -gt 0) {
        Write-Host ''
        Write-Host '  [提示] 检测到以下旧版压缩包，已自动跳过（不用手动删除也没关系）：' -ForegroundColor DarkYellow
        foreach ($ig in $ignored) {
            Write-Host "         - $($ig.Name)" -ForegroundColor DarkGray
        }
    }

    if ($corrupt.Count -gt 0) {
        Write-Host ''
        foreach ($bad in $corrupt) {
            Write-Host "  [压缩包损坏!] $($bad.Name) 无法读取（可能未下载完整），请重新下载！" -ForegroundColor Red
            $blockingErrors += "压缩包 $($bad.Name) 已损坏，请重新下载。"
        }
    }

    if ($blockingErrors.Count -gt 0) {
        Write-Host ''
        Write-Host '======================================================================' -ForegroundColor Red
        Write-Host '  暂时无法开始整合，请按下面提示补齐文件：' -ForegroundColor Red
        foreach ($err in $blockingErrors) {
            Write-Host "   * $err" -ForegroundColor Yellow
        }
        Write-Host ''
        Write-Host "  请把缺少或更新的压缩包放进： $workDir" -ForegroundColor Green
        Write-Host '======================================================================' -ForegroundColor Red
        if ($Auto) {
            exit 2
        }
        Write-Host ''
        $ans = Read-Host '放好压缩包后，直接按【回车】重新扫描；输入 Q 回车退出'
        if ($ans -match '^[qQ]$') { exit 1 }
        continue
    }

    # Ready to merge & extract!
    Write-Host ''
    Write-Host '----------------------------------------------------------------------' -ForegroundColor DarkGray
    Write-Host "检查通过！准备整合解压到：$outDir" -ForegroundColor Cyan

    $stage = [IO.Path]::GetFullPath((Join-Path $workDir ('.merge-' + [guid]::NewGuid().ToString('N'))))
    $backup = $outDir + '-备份-' + [guid]::NewGuid().ToString('N').Substring(0,8)
    try {
        Assert-InstallerClosed
        $z = [IO.Compression.ZipFile]::OpenRead($chosen[0].Path)
        try {
            $reader = [IO.StreamReader]::new($z.GetEntry('part_manifest.json').Open())
            try { $manifest = $reader.ReadToEnd() | ConvertFrom-Json } finally { $reader.Dispose() }
        } finally { $z.Dispose() }
        if ($manifest.SchemaVersion -ne 2 -or !$manifest.Parts) { throw "请使用支持热更新的新版 0 号核心包。" }
        [IO.Directory]::CreateDirectory($stage) | Out-Null
        foreach ($partId in 0,1,2,3) {
            if (!$chosen.ContainsKey($partId)) { continue }
            Write-Host "正在解压并校验 $partId 号包..."
            Expand-CheckedPart $chosen[$partId].Path $stage $partId
        }
        if (![IO.File]::Exists((Join-Path $stage '2RadeonNR-Installer.exe'))) { throw "缺少安装器" }
        if ([IO.Directory]::Exists($outDir)) {
            [IO.Directory]::Move($outDir,$backup)
            Write-Host "旧目录已备份至 $backup"
        }
        try { [IO.Directory]::Move($stage,$outDir) }
        catch {
            if ([IO.Directory]::Exists($backup)) { [IO.Directory]::Move($backup,$outDir) }
            throw
        }
    } catch {
        Write-Host "解压失败，未启用新版。$($_.Exception.Message)" -ForegroundColor Red
        if (!$Auto) { pause }
        exit 3
    }

    # Summarize available routes
    $routes = @()
    if ($chosen.ContainsKey(2)) { $routes += '普通 DX12 / Vulkan / DX11 路线' }
    if ($chosen.ContainsKey(3)) { $routes += 'RE 引擎（REFramework）路线' }
    $installerExe = Join-Path $outDir '2RadeonNR-Installer.exe'

    Write-Host ''
    Write-Host '======================================================================' -ForegroundColor Green
    Write-Host '  整合解压全部完成！' -ForegroundColor Green
    Write-Host "  程序版本：$($chosen[0].Version)" -ForegroundColor White
    Write-Host "  已就绪路线：$($routes -join ' + ')" -ForegroundColor White
    Write-Host "  整合目录：$outDir" -ForegroundColor White
    Write-Host '======================================================================' -ForegroundColor Green

    if ($Auto) {
        if (-not (Test-Path -LiteralPath $installerExe -PathType Leaf)) {
            Write-Host '[FAIL] 整合后未找到 2RadeonNR-Installer.exe' -ForegroundColor Red
            exit 3
        }
        exit 0
    }

    Write-Host ''
    $launch = Read-Host '直接按【回车】立刻打开安装器（2RadeonNR-Installer.exe）；输入 N 回车仅退出'
    if ($launch -notmatch '^[nN]$') {
        if (Test-Path -LiteralPath $installerExe -PathType Leaf) {
            Start-Process -FilePath $installerExe -WorkingDirectory $outDir
        } else {
            Write-Host '未找到 2RadeonNR-Installer.exe，请检查 0号程序包是否完整。' -ForegroundColor Red
            pause
        }
    }
    exit 0
}
