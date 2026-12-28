@echo off
setlocal
cd /d "%~dp0"
if "%~2"=="" (echo Usage: build.cmd path-to-opus-include path-to-opus.lib & exit /b 2)
if not defined VCToolsVersion call "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1
set "CC=cl.exe /nologo /std:c++20 /utf-8 /EHsc /O2 /DWIN32_LEAN_AND_MEAN /DNOMINMAX"
if not exist out mkdir out
%CC% /MD /Isdk120 test-vehicle.cpp /Fo:out\ /Fe:out\test-vehicle.exe || exit /b 1
out\test-vehicle.exe || exit /b 1
%CC% /MD /Isdk120 /LD vehicle_ui.cpp /Fo:out\ /link /OUT:out\VI-Radio-Vehicle.asi || exit /b 1
%CC% /MD /Isdk /I"%~1" /LD ola_plugin.cpp game_audio.cpp wheel_probe.cpp text_hook.cpp song_hook.cpp "%~2" /Fo:out\ /link /OUT:out\vi-radio-broadcast.asi || exit /b 1
%CC% /MT /Isdk /LD radio_names.cpp /Fo:out\ /link /OUT:out\radio-names.asi || exit /b 1
%CC% /MT /Isdk /LD radio_frame.cpp /Fo:out\ /link /OUT:out\radio-frame.asi || exit /b 1
%CC% /MT /Isdk /LD radio_logos.cpp /Fo:out\ /link /OUT:out\radio-logos.asi || exit /b 1
%CC% /MT /Isdk /LD vodka_adapter.cpp /Fo:out\ /link /OUT:out\vi-radio-vodka.asi || exit /b 1
