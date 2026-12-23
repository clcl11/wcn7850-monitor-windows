@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 (
    echo [build_user] vcvars64.bat failed
    exit /b 1
)
pushd "%~dp0"

echo [build_user] Compiling m2a_boot.exe ...
cl /nologo /W4 /WX /O2 /Zi m2a_boot.c /Fe:m2a_boot.exe /Fo:m2a_boot.obj /Fd:m2a_boot.pdb
if errorlevel 1 (
    popd
    echo [build_user] m2a_boot.exe compile FAILED
    exit /b 1
)

echo [build_user] Compiling m2b_qmi.exe ...
cl /nologo /W4 /WX /O2 /Zi wcn_mhi.c wcn_qmi.c m2b_main.c /Fe:m2b_qmi.exe /Fd:m2b_qmi.pdb
if errorlevel 1 (
    popd
    echo [build_user] m2b_qmi.exe compile FAILED
    exit /b 1
)

echo [build_user] Compiling m2c_wmi.exe ...
cl /nologo /W4 /WX /O2 /Zi wcn_mhi.c wcn_qmi.c wcn_ce.c wcn_htc_wmi.c m2c_main.c /Fe:m2c_wmi.exe /Fd:m2c_wmi.pdb
if errorlevel 1 (
    popd
    echo [build_user] m2c_wmi.exe compile FAILED
    exit /b 1
)

echo [build_user] Compiling m3_monitor.exe ...
cl /nologo /W4 /WX /O2 /Zi wcn_mhi.c wcn_qmi.c wcn_ce.c wcn_htc_wmi.c wcn_dp.c wcn_pcapng.c wcn_tx.c m3_main.c /Fe:m3_monitor.exe /Fd:m3_monitor.pdb
if errorlevel 1 (
    popd
    echo [build_user] m3_monitor.exe compile FAILED
    exit /b 1
)

popd
echo [build_user] OK: m2a_boot.exe, m2b_qmi.exe, m2c_wmi.exe, and m3_monitor.exe
endlocal
