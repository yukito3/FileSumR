@echo off
rem Builds bin\Release\FileSumR.exe. Extra arguments are passed on to MSBuild,
rem for example:  build.cmd /p:Configuration=Debug
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :no_vs

set "MSBUILD="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find MSBuild\**\Bin\MSBuild.exe`) do set "MSBUILD=%%i"
if not defined MSBUILD goto :no_vs

"%MSBUILD%" "%~dp0FileSumR.sln" /m /nologo /v:minimal /p:Configuration=Release /p:Platform=x64 %*
exit /b %errorlevel%

:no_vs
echo The MSVC C++ build tools were not found.
echo In Visual Studio Installer, add the "Desktop development with C++" workload,
echo or the individual components "MSVC Build Tools for x64/x86" and "Windows 11 SDK".
exit /b 1
