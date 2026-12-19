@echo off
setlocal EnableExtensions EnableDelayedExpansion
title MinerJMC Smart Pool Manager V4
cd /d "%~dp0"

rem ===== Settings =====
set "WALLET=bc1q7u4zf6f6f8m8mtaje00gzdgkzapq7grr60vt6s"
set "LOG=MinerJMC-SmartPool.log"
set "PROBER=%~dp0Test-Pool.ps1"
if not defined MINER  set "MINER=minerjmc-windows-x86_64.exe"
if not defined PSEXE  set "PSEXE=powershell.exe"
if not defined DELAY  set "DELAY=10"
if not defined MARGIN set "MARGIN=50"

rem ---- Pools in priority order. Earlier pools get a bonus of MARGIN ms each. ----
set "POOL_COUNT=4"
set "POOL1_NAME=CKPool Europe"  & set "POOL1_HOST=eusolo.ckpool.org"          & set "POOL1_PORT=3333"
set "POOL2_NAME=CKPool Main"    & set "POOL2_HOST=solo.ckpool.org"            & set "POOL2_PORT=3333"
set "POOL3_NAME=Braiins Solo"   & set "POOL3_HOST=solo.stratum.braiins.com"   & set "POOL3_PORT=3333"
set "POOL4_NAME=Public Pool"    & set "POOL4_HOST=public-pool.io"             & set "POOL4_PORT=3333"

if not exist "%MINER%" (
    echo ERROR: %MINER% not found next to this script!
    pause
    exit /b 1
)
if not exist "%PROBER%" (
    echo ERROR: Test-Pool.ps1 not found next to this script!
    pause
    exit /b 1
)

:MAIN
echo.
echo ==========================================
echo      MinerJMC SMART POOL MANAGER V4
echo ==========================================
set "BEST="
set "BESTSCORE=999999"

for /l %%i in (1,1,%POOL_COUNT%) do call :PROBE %%i

if not defined BEST (
    echo [%date% %time%] No pool reachable. Check internet/VPN. Retrying in 30 seconds...
    echo [%date% %time%] NO_POOL_REACHABLE >> "%LOG%"
    timeout /t 30 /nobreak >nul
    goto MAIN
)

call :MINE %BEST%
echo Switching in %DELAY% seconds...
timeout /t %DELAY% /nobreak >nul
goto MAIN

:PROBE
set "NAME=!POOL%1_NAME!"
set "H=!POOL%1_HOST!"
set "P=!POOL%1_PORT!"
set "MS=-1"
for /f "delims=" %%t in ('%PSEXE% -NoProfile -ExecutionPolicy Bypass -File "%PROBER%" -HostName !H! -Port !P!') do set "MS=%%t"
echo !MS!| findstr /r /x "[0-9][0-9]*" >nul || set "MS=-1"
if "!MS!"=="-1" (
    echo   !NAME!: unreachable
    echo [%date% %time%] PROBE !NAME! unreachable >> "%LOG%"
    goto :eof
)
set /a SCORE=MS + (%1 - 1) * MARGIN
echo   !NAME!: !MS! ms  (score !SCORE!)
echo [%date% %time%] PROBE !NAME! !MS!ms score=!SCORE! >> "%LOG%"
if !SCORE! LSS !BESTSCORE! (
    set "BESTSCORE=!SCORE!"
    set "BEST=%1"
)
goto :eof

:MINE
set "NAME=!POOL%1_NAME!"
set "H=!POOL%1_HOST!"
set "P=!POOL%1_PORT!"
echo.
echo [%date% %time%] >>> Selected: !NAME! (score !BESTSCORE!) - starting miner
echo [%date% %time%] CONNECT !NAME! >> "%LOG%"
call "%MINER%" --autotune -o "stratum+tcp://!H!:!P!" -u "%WALLET%" -p x
set "RC=!errorlevel!"
echo [%date% %time%] STOPPED !NAME! (exit code !RC!) >> "%LOG%"
goto :eof
