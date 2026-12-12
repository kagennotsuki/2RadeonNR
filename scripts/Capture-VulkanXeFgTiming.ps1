param(
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [ValidateRange(1, 120)][int]$DurationSeconds = 20,
    [ValidateRange(0, 30)][int]$ArmDelaySeconds = 0,
    [switch]$IncludeGpuQueue,
    [switch]$IncludeGuidePairing,
    [switch]$IncludeGuideSamples
)

$ErrorActionPreference = 'Stop'
$dir = (New-Item -ItemType Directory -Path $OutputDirectory -Force).FullName
$session = '2RadeonNR-XeFG-' + [Guid]::NewGuid().ToString('N').Substring(0, 8)
$etl = Join-Path $dir "$session.etl"
$xml = Join-Path $dir "$session.xml"
$gpuSession = "$session-GPU"
$gpuEtl = Join-Path $dir "$gpuSession.etl"
$gpuStarted = $false
$guideSession = "$session-Guides"
$guideEtl = Join-Path $dir "$guideSession.etl"
$guideXml = Join-Path $dir "$guideSession.xml"
$guidesStarted = $false
$keywordMask = 1
if ($IncludeGpuQueue) { $keywordMask = $keywordMask -bor 2 }
if ($IncludeGuideSamples) { $keywordMask = $keywordMask -bor 4 }
$keywords = '0x{0:X}' -f $keywordMask
$buffers = @()
if ($IncludeGuideSamples) { $buffers = @('-bs', '128', '-nb', '16', '96') }
if ($ArmDelaySeconds) {
    Write-Host "Capture starts in $ArmDelaySeconds seconds. Return to the game now."
    Start-Sleep -Seconds $ArmDelaySeconds
}

& logman start $session -ets -p '{bdad998f-39c2-49a4-a9db-5a4567eb05aa}' $keywords 5 -ct perf -o $etl @buffers
if ($LASTEXITCODE -ne 0) { throw 'Could not start the XeFG ETW capture.' }
try {
    if ($IncludeGuidePairing -or $IncludeGuideSamples) {
        & logman start $guideSession -ets -p '{89281877-4454-4dc3-8f61-b9b3a36e158d}' 0x1 5 -ct perf -o $guideEtl
        if ($LASTEXITCODE -ne 0) { throw 'Could not start the Vulkan guide pairing capture.' }
        $guidesStarted = $true
    }
    if ($IncludeGpuQueue) {
        & logman start $gpuSession -ets -p '{802ec45a-1e99-4b83-9920-87c98277ba9d}' 0x88001 5 -ct perf -o $gpuEtl
        if ($LASTEXITCODE -ne 0) { throw 'Could not start the DxgKrnl ETW capture.' }
        $gpuStarted = $true
    }
    Start-Sleep -Seconds $DurationSeconds
} finally {
    if ($gpuStarted) { & logman stop $gpuSession -ets }
    if ($guidesStarted) { & logman stop $guideSession -ets }
    & logman stop $session -ets
}

& tracerpt $etl -o $xml -of XML -lr -y
if ($LASTEXITCODE -ne 0) { throw "Could not decode $etl" }
if (-not (Select-String -LiteralPath $xml -Pattern 'Name="event_qpc"' -SimpleMatch -Quiet)) {
    Write-Warning 'No XeFG timing events captured. Check that the instrumented Vulkan worker is loaded and processing frames.'
}
Get-Item -LiteralPath $etl, $xml
if ($gpuStarted) { Get-Item -LiteralPath $gpuEtl }
if ($guidesStarted) {
    & tracerpt $guideEtl -o $guideXml -of XML -lr -y
    if ($LASTEXITCODE -ne 0) { throw "Could not decode $guideEtl" }
    if (-not (Select-String -LiteralPath $guideXml -Pattern 'Name="selected_aux_frame"' -SimpleMatch -Quiet)) {
        Write-Warning 'No guide pairing events captured. Check that the instrumented Vulkan plugin is loaded and capturing the game.'
    }
    Get-Item -LiteralPath $guideEtl, $guideXml
}
if ($IncludeGuideSamples -and -not (Select-String -LiteralPath $xml -Pattern 'Name="pixels"' -SimpleMatch -Quiet)) {
    Write-Warning 'No matching color, movement and depth samples were captured.'
}
