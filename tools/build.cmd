@echo off
setlocal
cd /d "%~dp0.."
if not exist build\blood.obj (
  echo Missing build\blood.obj. Run tools/windows-object.sh on the Blood build host first. >&2
  exit /b 1
)
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
where cl.exe >nul 2>nul || (
  for /f "usebackq tokens=*" %%i in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat"
)
cl /nologo /std:c17 /W3 /O2 /MT /utf-8 /Icsrc /Fo:build\ /Fe:build\typ0.exe csrc\windows\*.c csrc\oauth.c build\blood.obj /link /stack:16777216 advapi32.lib bcrypt.lib ws2_32.lib winhttp.lib synchronization.lib
if errorlevel 1 exit /b 1
if /i not "%~1"=="test" exit /b 0
cl /nologo /W3 /Fo:build\ /Fe:build\console.exe tools\ci\console.c || exit /b 1
node tools\ci\windows.mjs
