@echo off
setlocal
set "ROOT=%~dp0.."
set "PY=%ROOT%\.venv\Scripts\python.exe"
if not exist "%PY%" set "PY=python"

echo ====================================================================
echo  Luminol USB-C One-Click Incremental OTA Updater (shejicat/Luminol)
echo  Camera: Setup -^> USB -^> USB Mode -^> PC (Tether), connect USB-C
echo ====================================================================
"%PY%" "%ROOT%\tools\ota_sync.py" update --repo shejicat/Luminol %*
if errorlevel 1 (
    echo.
    echo [TIP] If GitHub is slow, try:  tools\ota_update.bat --mirror https://gh-proxy.com/
    echo [TIP] For local build sync:    tools\ota_update.bat --local
    pause
    exit /b 1
)
echo.
pause
