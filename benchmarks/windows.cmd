@echo off
setlocal
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%i"
call "%vs%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=C:\Program Files\LLVM\bin;%PATH%"
clang-cl /nologo /O2 /clang:-std=c23 /clang:-flto /clang:-fuse-ld=lld /clang:-Xclang /clang:-fasync-exceptions /D_CRT_SECURE_NO_WARNINGS bench.c /Fe:trial.exe || exit /b 1
trial.exe . > timings.csv
exit /b %errorlevel%
