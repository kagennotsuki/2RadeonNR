# Build standalone non-ASI RE Engine OtterRR provider (nvngx_dlssd.dll) via local MinGW-w64.
param(
    [string]$OtterSource = (Join-Path $PSScriptRoot '..\out\re-otterrr-dll\upstream213'),
    [string]$Out = (Join-Path $PSScriptRoot '..\out\re-otterrr-dll\candidate213'),
    [string]$MingwBin = (Join-Path $PSScriptRoot '..\..\工具链\mingw64\bin'),
    [switch]$ApplyPatch,
    [switch]$AllowUnknownBase
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$OtterSource = (Resolve-Path -LiteralPath $OtterSource).Path
$MingwBin = (Resolve-Path -LiteralPath $MingwBin).Path

$patchFile = Join-Path $repo 'src\optiscaler_host\re_otterrr_dlssd.patch'
$defFile = Join-Path $repo 'src\optiscaler_host\otterrr_dlssd.def'
if (-not (Test-Path -LiteralPath $patchFile -PathType Leaf)) { throw "Missing patch: $patchFile" }
if (-not (Test-Path -LiteralPath $defFile -PathType Leaf)) { throw "Missing def: $defFile" }

$gxx = Join-Path $MingwBin 'g++.exe'
$gcc = Join-Path $MingwBin 'gcc.exe'
$windres = Join-Path $MingwBin 'windres.exe'
$objdump = Join-Path $MingwBin 'objdump.exe'
$strip = Join-Path $MingwBin 'strip.exe'
foreach ($tool in @($gxx, $gcc, $windres, $objdump, $strip)) {
    if (-not (Test-Path -LiteralPath $tool -PathType Leaf)) { throw "Missing MinGW tool: $tool" }
}

# Strictly verify patch state via git apply --reverse/--check (never rely on substring match).
function Invoke-GitCheck([string]$RepoDir, [string[]]$GitArgs) {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & git -C $RepoDir @GitArgs 2>$null | Out-Null
        return ($LASTEXITCODE -eq 0)
    } finally {
        $ErrorActionPreference = $prev
    }
}

$legacyBase = '5680c6abbf6a43e4b96f675a51104632fc7f3a4f'
$base213 = '9ac6c5685e8ddb4333dbf5a442056afcc09e0cd6'
$head = (& git -C $OtterSource rev-parse --verify HEAD 2>$null)
if ($LASTEXITCODE -ne 0 -or -not $head) { throw "Cannot identify OtterRR source HEAD." }
$head = $head.Trim()
if ($head -notin @($legacyBase, $base213)) {
    if (-not $AllowUnknownBase) { throw "Unsupported OtterRR source HEAD '$head'." }
    Write-Warning "Unverified OtterRR source HEAD '$head'."
}
if ($head -eq $base213) {
    $patchFile = Join-Path $repo 'src\optiscaler_host\re_otterrr_dlssd_213.patch'
    if (-not (Test-Path -LiteralPath $patchFile -PathType Leaf)) { throw "Missing patch: $patchFile" }
}
$rawCapture = Test-Path -LiteralPath (Join-Path $OtterSource 'asi/src/rr_raw_capture.cpp') -PathType Leaf
if ($head -eq $base213 -and -not $rawCapture) { throw 'Missing OtterRR 2.1.3 raw capture source.' }

$isFullyApplied = Invoke-GitCheck $OtterSource @('apply', '--ignore-whitespace', '--reverse', '--check', $patchFile)
if (-not $isFullyApplied) {
    $canApplyClean = Invoke-GitCheck $OtterSource @('apply', '--ignore-whitespace', '--check', $patchFile)
    if ($canApplyClean) {
        if (-not $ApplyPatch) {
            throw "OtterSource is unpatched (clean baseline). Re-run with -ApplyPatch to apply $patchFile."
        }
        & git -C $OtterSource apply --ignore-whitespace --whitespace=nowarn $patchFile
        if ($LASTEXITCODE -ne 0) { throw "git apply failed for $patchFile ($LASTEXITCODE)" }
        if (-not (Invoke-GitCheck $OtterSource @('apply', '--ignore-whitespace', '--reverse', '--check', $patchFile))) {
            throw "Post-apply verification failed for $patchFile."
        }
        Write-Host "[patch] Applied $patchFile cleanly."
    } else {
        throw "OtterSource has conflicting or partially applied changes against $patchFile (both --reverse --check and --check failed)."
    }
} else {
    Write-Host "[patch] Verified $patchFile is already fully applied."
}

$Out = (New-Item -ItemType Directory -Force -Path $Out).FullName
$objDir = (New-Item -ItemType Directory -Force -Path (Join-Path $Out 'obj')).FullName

$savedPath = $env:PATH
Push-Location $OtterSource
try {
    $stamp = 're9'
    try {
        $s = (& git rev-parse --short HEAD 2>$null)
        if ($LASTEXITCODE -eq 0 -and $s) { $stamp = $s.Trim() }
    } catch {}

    $minhook = 'asi/third_party/minhook'
    $vkInc = 'asi/third_party/vulkan/include'
    $prefixFlags = @("-ffile-prefix-map=$OtterSource=otterrr", "-fdebug-prefix-map=$OtterSource=otterrr")
    $commonCxx = @(
        '-std=c++20', '-mf16c', '-O2', '-fno-strict-aliasing', '-DNDEBUG'
    ) + $prefixFlags + @(
        "-DOPENRR_BUILD_STAMP=\`"$stamp\`"",
        '-DONR_LT_DEEP=\"2,4,2,4\"',
        '-DONR_RR_BUILDING', '-DONR_RR_STATIC',
        "-I$vkInc", '-Igpu/include', '-Igpu/src', '-Iruntime/include', '-Iruntime/src',
        '-Iasi/src', "-I$minhook/include", "-I$objDir"
    )

    $cxxJobs = @(
        @('asi/src/rr_asi_main.cpp', 'rr_asi_main.o'),
        @('asi/src/rr_opti_plugin.cpp', 'rr_opti_plugin.o'),
        @('asi/src/rr_pe_control.cpp', 'rr_pe_control.o'),
        @('asi/src/rr_pe_config.cpp', 'rr_pe_config.o'),
        @('asi/src/rr_pe_vkdevice.cpp', 'rr_pe_vkdevice.o'),
        @('asi/src/rr_pe_d3d12split.cpp', 'rr_pe_d3d12split.o'),
        @('asi/src/rr_pe_log.cpp', 'rr_pe_log.o'),
        @('asi/src/rr_pe_crash.cpp', 'rr_pe_crash.o'),
        @('runtime/src/runtime.cpp', 'rt_runtime.o'),
        @('runtime/src/vk_host.cpp', 'rt_vk_host.o'),
        @('gpu/src/vk.cpp', 'gpu_vk.o'),
        @('gpu/src/d3d12.cpp', 'gpu_d3d12.o'),
        @('gpu/src/kernels.cpp', 'gpu_kernels.o'),
        @('gpu/src/weights.cpp', 'gpu_weights.o'),
        @('gpu/src/engine.cpp', 'gpu_engine.o')
    )
    # v2.1.3 links raw capture with the upstream standalone flags.
    if ($rawCapture) {
        $cxxJobs += ,@('asi/src/rr_raw_capture.cpp', 'rr_raw_capture.o')
    }
    $cJobs = @(
        @("$minhook/src/hook.c", 'mh_hook.o'),
        @("$minhook/src/trampoline.c", 'mh_trampoline.o'),
        @("$minhook/src/buffer.c", 'mh_buffer.o'),
        @("$minhook/src/hde/hde64.c", 'mh_hde.o')
    )

    # Preserve the existing MinGW escaped macro quotes under PowerShell 7.3+.
    $PSNativeCommandArgumentPassing = 'Legacy'
    $env:PATH = "$MingwBin;$env:PATH"
    Write-Host "[1/4] Compiling OtterRR C++/C/RC sources..."
    foreach ($job in $cxxJobs) {
        $o = Join-Path $objDir $job[1]
        if ($job[1] -eq 'rr_raw_capture.o') {
            & $gxx -std=c++20 -O2 -fno-strict-aliasing -DNDEBUG @prefixFlags "-DOPENRR_BUILD_STAMP=\`"$stamp\`"" -Iasi/src "-I$minhook/include" -c $job[0] -o $o
        } else {
            & $gxx @commonCxx -c $job[0] -o $o
        }
        if ($LASTEXITCODE -ne 0) { throw "g++ failed on $($job[0]) ($LASTEXITCODE)" }
    }
    foreach ($job in $cJobs) {
        $o = Join-Path $objDir $job[1]
        & $gcc -O2 @prefixFlags "-I$minhook/include" "-I$minhook/src" -c $job[0] -o $o
        if ($LASTEXITCODE -ne 0) { throw "gcc failed on $($job[0]) ($LASTEXITCODE)" }
    }
    $verObj = Join-Path $objDir 'version_rc.o'
    & $windres -Iruntime/include -O coff asi/src/version.rc -o $verObj
    if ($LASTEXITCODE -ne 0) { throw "windres failed ($LASTEXITCODE)" }

    $objs = @($cxxJobs | ForEach-Object { Join-Path $objDir $_[1] }) +
            @($cJobs | ForEach-Object { Join-Path $objDir $_[1] })
    $ldflags = @('-ld3d12', '-ldxgi', '-lole32', '-lbcrypt', '-lversion', '-static', '-static-libgcc', '-static-libstdc++')

    Write-Host "[2/4] Probing lazy Vulkan entry points..."
    $probeOut = Join-Path $objDir 'probe_null.dll'
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $probeLines = & $gxx -shared @objs @ldflags -o $probeOut 2>&1 | ForEach-Object { "$_" }
    $ErrorActionPreference = $prevEap
    if (Test-Path -LiteralPath $probeOut) { Remove-Item -LiteralPath $probeOut -Force }

    $vkSyms = @($probeLines | ForEach-Object {
        if ($_ -match 'undefined reference to [`'']_*(vk[A-Za-z0-9_@]+)') { $Matches[1] }
    } | Sort-Object -Unique)
    if ($vkSyms.Count -eq 0) { throw "Failed to discover Vulkan lazy entry points from link probe." }
    Write-Host "  Discovered $($vkSyms.Count) runtime-resolved Vulkan entry points."

    $asmLines = New-Object System.Collections.Generic.List[string]
    $asmLines.Add('// Generated by build_otterrr_re_dll.ps1. One tail jump per entry point.')
    $asmLines.Add('    .text')
    foreach ($sym in $vkSyms) {
        $asmLines.Add("    .globl $sym")
        $asmLines.Add("${sym}:")
        $asmLines.Add("    jmp *rr_vk_p_${sym}(%rip)")
    }
    $asmLines.Add('    .data')
    foreach ($sym in $vkSyms) {
        $asmLines.Add("    .globl rr_vk_p_${sym}")
        $asmLines.Add('    .align 8')
        $asmLines.Add("rr_vk_p_${sym}:")
        $asmLines.Add('    .quad rr_vk_unresolved')
    }
    $lazyS = Join-Path $objDir 'vulkan_lazy.s'
    [System.IO.File]::WriteAllText($lazyS, (($asmLines -join "`n") + "`n"), [System.Text.UTF8Encoding]::new($false))

    $cLines = New-Object System.Collections.Generic.List[string]
    $cLines.Add('// Generated by build_otterrr_re_dll.ps1.')
    $cLines.Add('#include <windows.h>')
    $cLines.Add('long rr_vk_unresolved(void) { return -3; }')
    foreach ($sym in $vkSyms) { $cLines.Add("extern void* rr_vk_p_${sym};") }
    $cLines.Add('static const char* const rr_vk_names[] = {' + (($vkSyms | ForEach-Object { "`"$_`"" }) -join ', ') + '};')
    $cLines.Add('static void** const rr_vk_slots[] = {' + (($vkSyms | ForEach-Object { "&rr_vk_p_$_" }) -join ', ') + '};')
    $cLines.Add(@'
#define RR_VK_COUNT (sizeof rr_vk_names / sizeof rr_vk_names[0])
static HMODULE rr_vk_from;
const char* rr_vk_source = "none";
int rr_vk_missing;
const char* rr_vk_first_missing = "";
static int rr_vk_prefer_wine = -1;
static int rr_vk_complete(HMODULE m) {
    for (unsigned i = 0; i < RR_VK_COUNT; ++i)
        if (!GetProcAddress(m, rr_vk_names[i])) return 0;
    return 1;
}
void rr_vk_load(void) {
    HMODULE m = 0;
    int wine = 0;
    if (rr_vk_prefer_wine != 1) {
        HMODULE wm = GetModuleHandleW(L"winevulkan.dll");
        if (wm && rr_vk_complete(wm)) { m = wm; wine = 1; }
    }
    if (!m) {
        m = GetModuleHandleW(L"vulkan-1.dll");
        if (!m) m = LoadLibraryW(L"vulkan-1.dll");
    }
    if (!m || m == rr_vk_from) return;
    rr_vk_from = m;
    rr_vk_source = wine ? "winevulkan.dll" : "vulkan-1.dll";
    rr_vk_missing = 0;
    rr_vk_first_missing = "";
    for (unsigned i = 0; i < RR_VK_COUNT; ++i) {
        void* p = (void*)GetProcAddress(m, rr_vk_names[i]);
        if (!p) {
            p = (void*)rr_vk_unresolved;
            if (!rr_vk_missing++) rr_vk_first_missing = rr_vk_names[i];
        }
        *rr_vk_slots[i] = p;
    }
}
void rr_vk_use_loader(int yes) {
    rr_vk_prefer_wine = yes ? 1 : 0;
    rr_vk_from = 0;
    rr_vk_load();
}
'@)
    $lazyC = Join-Path $objDir 'vulkan_lazy.c'
    [System.IO.File]::WriteAllText($lazyC, (($cLines -join "`n") + "`n"), [System.Text.UTF8Encoding]::new($false))

    $lazySObj = Join-Path $objDir 'vulkan_lazy_s.o'
    $lazyCObj = Join-Path $objDir 'vulkan_lazy_c.o'
    & $gcc -c $lazyS -o $lazySObj
    if ($LASTEXITCODE -ne 0) { throw "gcc failed on vulkan_lazy.s ($LASTEXITCODE)" }
    & $gcc -O2 @prefixFlags -c $lazyC -o $lazyCObj
    if ($LASTEXITCODE -ne 0) { throw "gcc failed on vulkan_lazy.c ($LASTEXITCODE)" }

    Write-Host "[3/4] Linking standalone nvngx_dlssd.dll..."
    $dllOut = Join-Path $Out 'nvngx_dlssd.dll'
    & $gxx -shared -o $dllOut $defFile @objs $verObj $lazySObj $lazyCObj @ldflags
    if ($LASTEXITCODE -ne 0) { throw "g++ link failed ($LASTEXITCODE)" }
    & $strip --strip-unneeded $dllOut
    if ($LASTEXITCODE -ne 0) { throw "strip failed ($LASTEXITCODE)" }

    Write-Host "[4/4] Verifying exports and imports..."
    $dump = & $objdump -p $dllOut
    $imports = @($dump | Select-String -Pattern 'DLL Name:' | ForEach-Object { $_.Line.Trim() })
    if ($imports -match 'vulkan-1\.dll') { throw "Unexpected static import of vulkan-1.dll!" }
    $ngxExports = @($dump | Select-String -Pattern 'NVSDK_NGX_D3D12_' | ForEach-Object { $_.Line.Trim() })
    if ($ngxExports.Count -lt 10) { throw "Expected 10 NVSDK_NGX_D3D12_* exports, found $($ngxExports.Count)." }

    $item = Get-Item -LiteralPath $dllOut
    $hash = (Get-FileHash -LiteralPath $dllOut -Algorithm SHA256).Hash
    Write-Host ("[build-otterrr-re-dll] OK {0} bytes | SHA256={1} -> {2}" -f $item.Length, $hash, $dllOut)
    Write-Host ("  NGX exports: {0} | Static imports: {1}" -f $ngxExports.Count, ($imports -join '; '))
} finally {
    $env:PATH = $savedPath
    Pop-Location
}
