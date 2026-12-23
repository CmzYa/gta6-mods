@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
set ROOT=%~dp0
if "%VH_SDK%"=="" set VH_SDK=%ROOT%..\..\vicehook-0.10.0\SDK
cd /d "%ROOT%"
cl /nologo /O2 /EHsc /std:c++20 /utf-8 /LD /D_CRT_SECURE_NO_WARNINGS ^
  /I "%VH_SDK%\inc" ^
  AutoDrive.cpp ^
  /Fe:AutoDrive.asi ^
  /link /LIBPATH:"%VH_SDK%\lib" ViceHook.lib user32.lib
if errorlevel 1 exit /b 1
dir AutoDrive.asi
