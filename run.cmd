@echo off
rem Windows counterpart of run.sh. Build first from an MSYS2 UCRT64 shell with `make`
rem (see README), or let this script call make when it is on PATH.
setlocal
cd /d "%~dp0"
where make >nul 2>nul && (make --silent || exit /b 1)
if not exist build\llmon.exe (
    echo build\llmon.exe is missing: build it with `make` in an MSYS2 UCRT64 shell first.
    exit /b 1
)
if not "%~1"=="" (
    build\llmon.exe %*
    exit /b %errorlevel%
)
where pyw >nul 2>nul && (start "" pyw -3 launcher.py & exit /b 0)
where pythonw >nul 2>nul && (start "" pythonw launcher.py & exit /b 0)
python launcher.py
