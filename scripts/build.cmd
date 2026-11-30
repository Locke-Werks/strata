@echo off
rem Configure, build and test in the MSVC x64 environment.
rem Usage: scripts\build.cmd [build-dir] [Debug|Release]
setlocal
set "BUILD_DIR=%~1"
if "%BUILD_DIR%"=="" set "BUILD_DIR=build"
set "CONFIG=%~2"
if "%CONFIG%"=="" set "CONFIG=Release"

if defined VSCMD_VER goto :haveenv
if not defined VSDIR set "VSDIR=%ProgramFiles%\Microsoft Visual Studio\2022\Community"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:haveenv

pushd "%~dp0.."
cmake --preset windows -B "%BUILD_DIR%" || goto :fail
cmake --build "%BUILD_DIR%" --config %CONFIG% || goto :fail
ctest --test-dir "%BUILD_DIR%" -C %CONFIG% --output-on-failure || goto :fail
popd
exit /b 0

:fail
popd
exit /b 1
