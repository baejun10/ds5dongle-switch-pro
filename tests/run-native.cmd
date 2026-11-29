@echo off
setlocal
cd /d "%~dp0.."
if not exist build-tests mkdir build-tests
where cl >nul 2>nul
if not errorlevel 1 goto :compile
if exist "C:\BuildTools\Common7\Tools\VsDevCmd.bat" (
    call "C:\BuildTools\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul
) else (
    for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%I\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul
)
if errorlevel 1 exit /b 1
:compile
cl /nologo /W4 /WX /std:c11 /Isrc tests\host_trace_test.c /Fo:build-tests\ /Fe:build-tests\host_trace_test.exe
if errorlevel 1 exit /b 1
build-tests\host_trace_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\firmware_update_test.c src\firmware_update.c /Fo:build-tests\ /Fe:build-tests\firmware_update_test.exe
if errorlevel 1 exit /b 1
build-tests\firmware_update_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\bond_reconnect_test.c /Fo:build-tests\ /Fe:build-tests\bond_reconnect_test.exe
if errorlevel 1 exit /b 1
build-tests\bond_reconnect_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\mode_shortcut_test.c /Fo:build-tests\ /Fe:build-tests\mode_shortcut_test.exe
if errorlevel 1 exit /b 1
build-tests\mode_shortcut_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\switch_pro_test.c src\switch_pro.c src\switch_usb.c /Fo:build-tests\ /Fe:build-tests\switch_pro_test.exe
if errorlevel 1 exit /b 1
build-tests\switch_pro_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\xbox_test.c src\xbox.c /Fo:build-tests\ /Fe:build-tests\xbox_test.exe
if errorlevel 1 exit /b 1
build-tests\xbox_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\pro2_test.c src\pro2.c src\pro2_motion.c src\ns2_motion_pdu.c src\ns2_pairing_crypto.c src\xbox.c src\switch_pro.c /Fo:build-tests\ /Fe:build-tests\pro2_test.exe
if errorlevel 1 exit /b 1
build-tests\pro2_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\switch_test_test.c src\switch_test.c src\switch_pro.c /Fo:build-tests\ /Fe:build-tests\switch_test_test.exe
if errorlevel 1 exit /b 1
build-tests\switch_test_test.exe

if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\audio_retry_test.c /Fo:build-tests\ /Fe:build-tests\audio_retry_test.exe
if errorlevel 1 exit /b 1
build-tests\audio_retry_test.exe

if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\pro2_motion_test.c src\pro2_motion.c src\ns2_motion_pdu.c /Fo:build-tests\ /Fe:build-tests\pro2_motion_test.exe
if errorlevel 1 exit /b 1
build-tests\pro2_motion_test.exe
if errorlevel 1 exit /b 1
cl /nologo /W4 /WX /std:c11 /Isrc tests\battery_light_test.c /Fo:build-tests\ /Fe:build-tests\battery_light_test.exe
if errorlevel 1 exit /b 1
build-tests\battery_light_test.exe
