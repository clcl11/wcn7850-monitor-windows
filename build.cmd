@echo off
setlocal
rem Use the installed WDK integration or an optional local toolset.
rem Usage: build.cmd [path\to\project.vcxproj]
if not defined AdditionalVCTargetsPath if exist "%~dp0msbuild\wdktoolset\Platforms" set "AdditionalVCTargetsPath=%~dp0msbuild\wdktoolset\"

set "MSBUILD=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe"
if not exist "%MSBUILD%" (
    echo [build] MSBuild not found: "%MSBUILD%"
    exit /b 1
)

if "%~1"=="" (
    set "PROJ=%~dp0wcnmon.vcxproj"
) else (
    set "PROJ=%~1"
)

echo [build] toolset root: %AdditionalVCTargetsPath%
echo [build] project:      %PROJ%
echo [build] config:       Release^|x64

"%MSBUILD%" "%PROJ%" /p:Configuration=Release /p:Platform=x64 /nologo /v:m
set "RC=%ERRORLEVEL%"
endlocal & exit /b %RC%
