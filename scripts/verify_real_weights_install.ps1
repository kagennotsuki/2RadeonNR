<#
.SYNOPSIS
    Isolated real-weight end-to-end verification for 2RadeonNR-Installer.exe.
.DESCRIPTION
    Exercises real extraction (dlssnr_extract_model.exe), RDNA3/RDNA4 delta patching,
    INT4 quantization (dlssnr-int4-weights.exe), deployment, SHA-256 verification of
    every expected weight in modeltools, and clean uninstall in an isolated %TEMP% directory.
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$AppDir,

    [string]$SourceDll = "E:\全新AI工作区\跨卡NR\权重文件\英伟达各类dll文件\nvngx_dlssnr.dll\310.9.16\nvngx_dlssnr.dll",

    [switch]$KeepTemp
)

$ErrorActionPreference = "Stop"

$appFull = (Resolve-Path $AppDir).Path
$exePath = Join-Path $appFull "2RadeonNR-Installer.exe"
$mtDir = Join-Path $appFull "payload\redotter\modeltools"

if (-not (Test-Path $exePath)) { throw "Installer not found: $exePath" }
if (-not (Test-Path $mtDir)) { throw "modeltools directory not found: $mtDir" }
if (-not (Test-Path $SourceDll)) { throw "Real 310.9.16 nvngx_dlssnr.dll not found: $SourceDll" }

# Discover all expected derived weight hashes dynamically from modeltools\**\*.bin.sha256
$expectedHashes = [ordered]@{}
Get-ChildItem $mtDir -Recurse -Filter "*.bin.sha256" | Sort-Object FullName | ForEach-Object {
    $binName = $_.Name.Substring(0, $_.Name.Length - 7) # strip ".sha256"
    $token = (Get-Content $_.FullName -Raw).Trim().Split()[0].ToUpper()
    if ($token.Length -ne 64) { throw "Invalid SHA-256 file: $($_.FullName)" }
    $expectedHashes[$binName] = $token
}
if ($expectedHashes.Count -eq 0) { throw "No *.bin.sha256 files found under $mtDir" }

$isoRoot = Join-Path $env:TEMP ("2radeonnr-real-weights-verify-" + [Guid]::NewGuid().ToString("N"))
$gameDir = Join-Path $isoRoot "FakeGame"
$statePath = Join-Path $isoRoot "state.json"

try {
    New-Item -ItemType Directory -Path $gameDir -Force | Out-Null
    Copy-Item $exePath (Join-Path $gameDir "FakeGame.exe") -Force

    $asm = [System.Reflection.Assembly]::LoadFrom($exePath)
    $gameType = $asm.GetType("RadeonInstaller.Game")
    $instType = $asm.GetType("RadeonInstaller.Installer")
    $optType  = $asm.GetType("RadeonInstaller.InstallOptions")
    $setType  = $asm.GetType("RadeonInstaller.Settings")

    [string]$fakeExe = Join-Path $gameDir "FakeGame.exe"
    $game = $gameType.GetMethod("FromExe").Invoke($null, [object[]]@($fakeExe))
    $inst = [Activator]::CreateInstance($instType, [object[]]@([string]$appFull, [string]$statePath, [bool]$true))
    $opt  = [Activator]::CreateInstance($optType)
    $opt.OpenRr = $false
    $opt.CrossGpuNr = $true
    $opt.WeightSource = $SourceDll
    $settings = [Activator]::CreateInstance($setType)

    $sw = [Diagnostics.Stopwatch]::StartNew()
    $plan = $inst.Plan($game, $opt, $settings)
    $report = [Action[string]]{
        param($msg)
        if ($msg -match "提取|生成|量化|部署") { Write-Host "  [INST] $msg" }
    }
    $inst.Install($game, $opt, $plan, $report)
    $sw.Stop()

    $nrDir = Join-Path $gameDir "dlssnr-amd"
    foreach ($baseBin in @("CC_SILVER_AARDWOLD.bin", "CC_SMALL_FP8.bin")) {
        $bp = Join-Path $nrDir $baseBin
        if (-not (Test-Path $bp) -or (Get-Item $bp).Length -le 0) {
            throw "Missing or empty base weight: $baseBin"
        }
        Write-Host "  [OK] $baseBin ($((Get-Item $bp).Length) B)"
    }

    foreach ($kv in $expectedHashes.GetEnumerator()) {
        $fp = Join-Path $nrDir $kv.Key
        if (-not (Test-Path $fp)) { throw "Missing derived weight in game dlssnr-amd: $($kv.Key)" }
        $actual = (Get-FileHash $fp -Algorithm SHA256).Hash.ToUpper()
        if ($actual -ne $kv.Value) {
            throw "SHA-256 mismatch for $($kv.Key): actual=$actual expected=$($kv.Value)"
        }
        Write-Host "  [OK] $($kv.Key) SHA256=$actual"
    }

    $leftover = $inst.Uninstall($game, [Action[string]]{ param($m) })
    if ($leftover -ne 0) { throw "Uninstall reported $leftover leftover items" }
    Write-Host "REAL_WEIGHTS_INSTALL_VERIFY_PASS (base=2, derived=$($expectedHashes.Count), elapsed=$([math]::Round($sw.Elapsed.TotalSeconds,1))s)"
} finally {
    if (-not $KeepTemp -and (Test-Path $isoRoot)) {
        Remove-Item $isoRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
