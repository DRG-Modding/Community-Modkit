@echo off
setlocal enabledelayedexpansion
pushd "%~dp0"

set "INSTALL_DIR=C:\Program Files (x86)\Steam\steamapps\common\Deep Rock Galactic"
set "PAKS_DIR=%INSTALL_DIR%\FSD\Content\Paks"
set "WIN64_DIR=%INSTALL_DIR%\FSD\Binaries\Win64"
set "APP_MANIFEST=%INSTALL_DIR%\..\..\appmanifest_548430.acf"
set "GAME_ID=548430"
set "PROCESS_NAME=FSD-Win64-Shipping"
set "WAIT_TIME=45"

set "JMAP_DUMPER_PATH=%~dp0\jmap_dumper\jmap_dumper.exe"
set "TABLE_DUMPER_PATH=%~dp0\TableGraph\TableGraph.exe"
set "COOKED_EXPORT_PATH=%~dp0\CookedExport\CookedExport.exe"
set "CUE4PARSE_VERSION=GAME_UE4_27"

@REM remove these from ue4ss/mint from being loaded during game load
set "HOOK_DLLS=x3daudio1_7.dll dwmapi.dll xinput1_3.dll" 
set "MODS_PAK=mods_P.pak"

echo.

echo Reading game build id from appmanifest...
if not exist "%APP_MANIFEST%" (
    echo ERROR: appmanifest not found at: "%APP_MANIFEST%"
    goto :fail
)
set "GAME_VERSION="
for /f "usebackq tokens=2" %%i in (`findstr /c:"\"buildid\"" "%APP_MANIFEST%"`) do set "GAME_VERSION=%%~i"
if "%GAME_VERSION%"=="" (
    echo ERROR: Could not read buildid from appmanifest
    goto :fail
)
echo Game build id detected: %GAME_VERSION%

set PATTERNSLEUTH_RES_EngineVersion=4.27
set "OUTPUT_JMAP_PATH=..\Content\DynamicClasses\FSD-%GAME_VERSION%.jmap.gz"
set "OUTPUT_USMAP_PATH=FSD-%GAME_VERSION%.usmap"
set "OUTPUT_HEADERS_PATH=Headers.hpp"
set "INDEX_PATH=DataIndex.json"
set "ASSET_SNAPSHOT_PATH=%~dp0AssetSnapshot.txt"
set "AR_PATH=%~dp0..\AssetRegistry.bin"
set "LOCRES_PATH=%~dp0Localisations.json"
echo Output files will be:
echo   - %OUTPUT_JMAP_PATH%
echo   - %OUTPUT_USMAP_PATH%
echo   - %OUTPUT_HEADERS_PATH%
echo   - %INDEX_PATH%
echo   - %ASSET_SNAPSHOT_PATH%
echo   - %AR_PATH%
echo   - %LOCRES_PATH%
echo.

if not exist "..\Content\DynamicClasses" mkdir "..\Content\DynamicClasses"

set "DISABLED_DLLS="
for %%d in (%HOOK_DLLS%) do (
    if exist "%WIN64_DIR%\%%d" (
        echo Disabling hook DLL: %%d
        ren "%WIN64_DIR%\%%d" "%%d.bak"
        if errorlevel 1 (
            echo ERROR: Failed to rename %%d
        ) else (
            set "DISABLED_DLLS=!DISABLED_DLLS! %%d"
        )
    )
)
set "MODS_PAK_DISABLED=0"
if exist "%PAKS_DIR%\%MODS_PAK%" (
    echo Disabling mods pak: %MODS_PAK%
    ren "%PAKS_DIR%\%MODS_PAK%" "%MODS_PAK%.bak"
    if errorlevel 1 (
        echo ERROR: Failed to rename %MODS_PAK%
    ) else (
        set "MODS_PAK_DISABLED=1"
    )
)
echo.

echo Deleting existing FSD*.jmap.gz and FSD*.usmap files...
for %%f in ("..\Content\DynamicClasses\FSD*.jmap.gz") do (
    echo Deleting: %%f
    del "%%f"
)
for %%f in ("FSD*.usmap") do (
    echo Deleting: %%f
    del "%%f"
)
echo.

echo Launching Deep Rock Galactic via Steam: steam://rungameid/%GAME_ID%
start "" "steam://rungameid/%GAME_ID%"
echo Waiting %WAIT_TIME% seconds for game to load...
powershell -NoProfile -Command "Start-Sleep -Seconds %WAIT_TIME%"
echo.

set "PID="
for /f "tokens=2" %%i in ('tasklist /fi "imagename eq %PROCESS_NAME%.exe" /fo table /nh 2^>nul') do (
    set "PID=%%i"
    goto :found_process
)
echo ERROR: Game process '%PROCESS_NAME%.exe' not found!
echo Make sure the game has fully loaded and try again.
call :restore
goto :fail

:found_process
echo Game process found with PID: %PID%
echo Command: "%JMAP_DUMPER_PATH%" --pid %PID% --suzie "%OUTPUT_JMAP_PATH%"
"%JMAP_DUMPER_PATH%" --pid %PID% --suzie "%OUTPUT_JMAP_PATH%"
if errorlevel 1 (
    echo WARNING: jmap_dumper for .jmap.gz failed or returned an error
) else if exist "%OUTPUT_JMAP_PATH%" (
    echo SUCCESS: File created: "%OUTPUT_JMAP_PATH%"
) else (
    echo ERROR: .jmap.gz file not found after dump!
)
echo.

echo Closing game process (PID: %PID%)...
taskkill /pid %PID% /f >nul 2>&1
if errorlevel 1 (
    echo WARNING: Failed to close game process. You may need to close it manually.
) else (
    echo Game closed successfully
)
powershell -NoProfile -Command "Start-Sleep -Seconds 2"
echo.

echo Command: "%JMAP_DUMPER_PATH%" --jmap "%OUTPUT_JMAP_PATH%" "%OUTPUT_USMAP_PATH%"
"%JMAP_DUMPER_PATH%" --jmap "%OUTPUT_JMAP_PATH%" "%OUTPUT_USMAP_PATH%"
if errorlevel 1 (echo WARNING: .usmap dump failed) else (echo SUCCESS: "%OUTPUT_USMAP_PATH%")
echo.

echo Command: "%JMAP_DUMPER_PATH%" --jmap "%OUTPUT_JMAP_PATH%" --no-offsets "%OUTPUT_HEADERS_PATH%"
"%JMAP_DUMPER_PATH%" --jmap "%OUTPUT_JMAP_PATH%" --no-offsets "%OUTPUT_HEADERS_PATH%"
if errorlevel 1 (echo WARNING: Headers.hpp dump failed) else (echo SUCCESS: "%OUTPUT_HEADERS_PATH%")
echo.

echo Command: "%TABLE_DUMPER_PATH%" --pak-dir "%PAKS_DIR%" --mappings "%OUTPUT_USMAP_PATH%" --version %CUE4PARSE_VERSION% --export "%INDEX_PATH%"
"%TABLE_DUMPER_PATH%" --pak-dir "%PAKS_DIR%" --mappings "%OUTPUT_USMAP_PATH%" --version %CUE4PARSE_VERSION% --export "%INDEX_PATH%"
if errorlevel 1 (echo WARNING: TableGraph failed) else (echo SUCCESS: "%INDEX_PATH%")
echo.

echo Command: "%COOKED_EXPORT_PATH%" -p "%PAKS_DIR%" -m "%OUTPUT_USMAP_PATH%" --version %CUE4PARSE_VERSION% -dra -ipp "Engine/" -ro "%ASSET_SNAPSHOT_PATH%"
"%COOKED_EXPORT_PATH%" -p "%PAKS_DIR%" -m "%OUTPUT_USMAP_PATH%" --version %CUE4PARSE_VERSION% -dra -ipp "Engine/" -ro "%ASSET_SNAPSHOT_PATH%"
if errorlevel 1 (echo WARNING: asset snapshot failed) else (echo SUCCESS: "%ASSET_SNAPSHOT_PATH%")
echo.

echo Command: "%COOKED_EXPORT_PATH%" -p "%PAKS_DIR%" --version %CUE4PARSE_VERSION% -erb -arbo "%AR_PATH%"
"%COOKED_EXPORT_PATH%" -p "%PAKS_DIR%" --version %CUE4PARSE_VERSION% -erb -arbo "%AR_PATH%"
if errorlevel 1 (echo WARNING: asset registry export failed) else (echo SUCCESS: "%AR_PATH%")
echo.

echo Command: "%COOKED_EXPORT_PATH%" -p "%PAKS_DIR%" --version %CUE4PARSE_VERSION% -dl "FSD/Content/Localization/Game/en/Game.locres" "%LOCRES_PATH%"
"%COOKED_EXPORT_PATH%" -p "%PAKS_DIR%" --version %CUE4PARSE_VERSION% -dl "FSD/Content/Localization/Game/en/Game.locres" "%LOCRES_PATH%"
if errorlevel 1 (echo WARNING: locres dump failed) else (echo SUCCESS: "%LOCRES_PATH%")
echo.

call :restore
echo Done
popd
pause
exit /b 0

:restore
for %%d in (%DISABLED_DLLS%) do (
    echo Restoring hook DLL: %%d
    ren "%WIN64_DIR%\%%d.bak" "%%d"
    if errorlevel 1 echo ERROR: Failed to restore %%d
)
if "%MODS_PAK_DISABLED%"=="1" (
    echo Restoring mods pak: %MODS_PAK%
    ren "%PAKS_DIR%\%MODS_PAK%.bak" "%MODS_PAK%"
    if errorlevel 1 echo ERROR: Failed to restore %MODS_PAK%
)
set "DISABLED_DLLS="
set "MODS_PAK_DISABLED=0"
exit /b 0

:fail
popd
pause
exit /b 1
