@echo off
setlocal
cd /d "%~dp0"
set "PYTHONPATH=%CD%\..\guest-deps;%PYTHONPATH%"
set "PYTHONUTF8=1"
set "PY=python"
if exist "D:\anaconda3\python.exe" set "PY=D:\anaconda3\python.exe"
"%PY%" -c "import PIL,qrcode" 2>nul
if errorlevel 1 "%PY%" -m pip install --user Pillow qrcode
"%PY%" -u scripts\start_demo.py %*
if errorlevel 1 pause
