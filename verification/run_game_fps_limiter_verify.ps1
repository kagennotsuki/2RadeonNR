$ErrorActionPreference = 'Stop'
$repo = Resolve-Path (Join-Path $PSScriptRoot '..')
$out = Join-Path $repo 'out\verification'
if (-not (Test-Path -LiteralPath $out)) { New-Item -ItemType Directory -Path $out -Force | Out-Null }
$out = (Resolve-Path -LiteralPath $out).Path
$src = Join-Path $repo 'src'
$vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $vcvars)) {
    $vcvars = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
}
if (-not (Test-Path -LiteralPath $vcvars)) { throw 'vcvars64.bat not found.' }
$source = Join-Path $repo 'verification\game_fps_limiter_verify.cpp'
$exe = Join-Path $out 'game_fps_limiter_verify.exe'
$incs = @(
    $src,
    (Join-Path $src 'xefg'),
    (Join-Path $src 'xefg\inc'),
    (Join-Path $repo 'third_party\minhook\include')
) | ForEach-Object { "/I`"$_`"" }
$cl = @(
    'cl /nologo /O2 /EHsc /std:c++20 /utf-8',
    '/DWIN32_LEAN_AND_MEAN /DNOMINMAX',
    ($incs -join ' '),
    "`"$source`"",
    "/Fo`"$out\\`" /Fe`"$exe`"",
    '/link /MACHINE:x64 kernel32.lib user32.lib'
) -join ' '
$cmd = "`"$vcvars`" >nul 2>&1 && cd /d `"$repo`" && $cl"
& cmd.exe /c $cmd
if ($LASTEXITCODE -ne 0) { throw "compile failed exit=$LASTEXITCODE" }
& $exe
if ($LASTEXITCODE -ne 0) { throw "verification failed exit=$LASTEXITCODE" }

$logSource = Join-Path $repo 'verification\diag_log_writer_verify.cpp'
$logExe = Join-Path $out 'diag_log_writer_verify.exe'
$logCl = @(
    'cl /nologo /O2 /EHsc /std:c++20 /utf-8',
    '/DWIN32_LEAN_AND_MEAN /DNOMINMAX',
    "/I`"$src`"",
    "`"$logSource`"",
    "/Fo`"$out\\`" /Fe`"$logExe`"",
    '/link /MACHINE:x64 kernel32.lib'
) -join ' '
$logCmd = "`"$vcvars`" >nul 2>&1 && cd /d `"$repo`" && $logCl"
& cmd.exe /c $logCmd
if ($LASTEXITCODE -ne 0) { throw "log verification compile failed exit=$LASTEXITCODE" }
& $logExe (Join-Path $out 'diag_log_writer_verify.log')
if ($LASTEXITCODE -ne 0) { throw "log verification failed exit=$LASTEXITCODE" }
