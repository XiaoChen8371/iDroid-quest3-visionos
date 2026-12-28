@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
setlocal EnableDelayedExpansion
set "PATH=%~dp0..\..\tools\platform-tools;%PATH%"
set "TARGET_SERIAL=%~1"
if "%TARGET_SERIAL%"=="" set "TARGET_SERIAL=%QUEST_SERIAL%"

for /f "skip=1 tokens=1,2" %%D in ('adb.exe devices') do if "%%E"=="device" (
    set "MATCH="
    if defined TARGET_SERIAL (
        if /i "%%D"=="!TARGET_SERIAL!" set "MATCH=1"
        if not defined MATCH for /f "tokens=1" %%S in ('adb.exe -s "%%D" shell getprop ro.serialno') do if /i "%%S"=="!TARGET_SERIAL!" set "MATCH=1"
    ) else (
        for /f "tokens=1" %%M in ('adb.exe -s "%%D" shell getprop ro.product.manufacturer') do (
            if /i "%%M"=="Oculus" set "MATCH=1"
            if /i "%%M"=="Meta" set "MATCH=1"
        )
    )
    if defined MATCH (
        adb.exe -s "%%D" shell am force-stop dev.visiondroid.vr
        if errorlevel 1 goto failed
        echo iDroid VR stopped on %%D. Application data retained.
        exit /b 0
    )
)
:failed
echo Quest headset unavailable. Check USB or wireless debugging, or pass a serial: exit-quest-vr.cmd ^<serial^>
pause
exit /b 1

