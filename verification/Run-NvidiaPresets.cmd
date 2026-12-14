@echo off
setlocal EnableExtensions DisableDelayedExpansion
pushd "%~dp0" || exit /b 1
set "result=1"
set "found="
set "bad="
if not exist "reports" mkdir "reports"
if not exist "reports" goto finish
set "log=reports\preset-%RANDOM%-%RANDOM%.log"
echo NVIDIA NR model comparison > "%log%"
if not exist "nvidia_nr_probe.exe" (
    echo Missing nvidia_nr_probe.exe. Extract the whole ZIP. >> "%log%"
    goto show
)
nvidia_nr_probe.exe --model-check runtime >> "%log%" 2>&1
if errorlevel 1 goto show
if not exist "runtime\nvngx.dll_dlssnr.dll" (
    echo Missing runtime forwarder DLL. >> "%log%"
    goto show
)
nvidia_nr_probe.exe --list > "%log%.cards" 2>&1
if errorlevel 1 (
    type "%log%.cards" >> "%log%"
    goto show
)
type "%log%.cards" >> "%log%"
for /f "usebackq tokens=1,2" %%A in ("%log%.cards") do (
    if /I "%%B"=="vendor=10DE" (
        set "found=yes"
        echo Testing NVIDIA %%A ...
        nvidia_nr_probe.exe --worker %%A --runtime-dir runtime --suite presets >> "%log%" 2>&1
        if errorlevel 1 set "bad=yes"
    )
)
if not defined found (
    echo No NVIDIA adapter detected. >> "%log%"
    goto show
)
if not defined bad set "result=0"
:show
type "%log%"
echo Report: %log%
:finish
if "%result%"=="0" (echo PASS) else (echo FAILED OR INCONCLUSIVE)
if /I not "%~1"=="--quiet" pause
popd
exit /b %result%
