@echo off
setlocal EnableExtensions EnableDelayedExpansion
title MinerJMC Smart Pool Manager V3
cd /d "%~dp0"

set "WALLET=PUT_YOUR_BTC_ADDRESS_HERE"
set "MINER=minerjmc-windows-x86_64.exe"
set "LOG=MinerJMC-SmartPool.log"
set "DELAY=10"
set "MARGIN=50"

rem Highest share difficulty you accept. Some pools ignore the "lower difficulty" request and keep e.g. 8000
rem (= one share per ~2 weeks). The miner then quits with exit code 42 and this script tries the next pool.
set "MAXDIFF=1.5"

rem Extra miner options, e.g.  -t 5   (4 CPU threads + 1 for the GPU on a 4-thread CPU)
rem Leave empty for the default:  set "EXTRA="
set "EXTRA="

rem ---- Pools in priority order. Earlier pools get a bonus of MARGIN ms each. ----
set "POOL_COUNT=4"
set "POOL1_NAME=CKPool Main"    & set "POOL1_HOST=solo.ckpool.org"            & set "POOL1_PORT=3333"
set "POOL2_NAME=CKPool Europe"  & set "POOL2_HOST=eusolo.ckpool.org"          & set "POOL2_PORT=3333"
set "POOL3_NAME=Braiins Solo"   & set "POOL3_HOST=solo.stratum.braiins.com"   & set "POOL3_PORT=3333"
set "POOL4_NAME=Public Pool"    & set "POOL4_HOST=public-pool.io"             & set "POOL4_PORT=3333"

if "%WALLET%"=="PUT_YOUR_BTC_ADDRESS_HERE" (
    echo Edit this file and put your Bitcoin address in WALLET first.
    pause
    exit /b 1
)
if not exist "%MINER%" (
    echo ERROR: %MINER% not found!
    pause
    exit /b 1
)
if not exist "%~dp0Test-Pool.ps1" (
    echo ERROR: Test-Pool.ps1 not found next to this script!
    pause
    exit /b 1
)

:MAIN
echo.
echo ==========================================
echo      MinerJMC SMART POOL MANAGER V3
echo ==========================================
set "BEST="
set "BESTSCORE=999999"

for /l %%i in (1,1,%POOL_COUNT%) do call :PROBE %%i

if not defined BEST if defined ANYBAD (
    echo [%date% %time%] Every reachable pool keeps a high share difficulty - mining anyway without the limit.
    echo [%date% %time%] ALL_POOLS_HIGH_DIFF >> "%LOG%"
    for /l %%i in (1,1,%POOL_COUNT%) do set "BAD%%i="
    set "ANYBAD="
    set "NOLIMIT=1"
    goto MAIN
)
if not defined BEST (
    echo [%date% %time%] No pool reachable. Retrying in 30 seconds...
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
if defined BAD%1 (
    echo   %NAME%: skipped ^(keeps a high share difficulty^)
    goto :eof
)
for /f %%t in ('powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Test-Pool.ps1" -HostName %H% -Port %P%') do set "MS=%%t"
if "%MS%"=="-1" (
    echo   %NAME%: unreachable
    goto :eof
)
set /a SCORE=%MS% + (%1 - 1) * %MARGIN%
echo   %NAME%: %MS% ms
if %SCORE% LSS %BESTSCORE% (
    set "BESTSCORE=%SCORE%"
    set "BEST=%1"
)
goto :eof

:MINE
set "NAME=!POOL%1_NAME!"
set "H=!POOL%1_HOST!"
set "P=!POOL%1_PORT!"
echo.
echo [%date% %time%] Mining on %NAME%
echo [%date% %time%] CONNECT %NAME% >> "%LOG%"
set "LIMIT=--max-pool-diff %MAXDIFF%"
if defined NOLIMIT set "LIMIT="
"%MINER%" --autotune %EXTRA% %LIMIT% -o "stratum+tcp://%H%:%P%" -u "%WALLET%" -p x
set "RC=%errorlevel%"
echo [%date% %time%] STOPPED %NAME% (exit code %RC%) >> "%LOG%"
if "%RC%"=="42" (
    set "BAD%1=1"
    set "ANYBAD=1"
    echo [%date% %time%] %NAME% keeps the share difficulty above %MAXDIFF% - trying another pool.
    echo [%date% %time%] HIGH_DIFF %NAME% >> "%LOG%"
)
goto :eof
