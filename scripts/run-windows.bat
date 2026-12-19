@echo off
rem MinerJMC - auto-tuned CPU/GPU solo miner with automatic restart.
rem Put this file next to minerjmc-windows-x86_64.exe and replace YOUR_BTC_ADDRESS.
title MinerJMC
cd /d "%~dp0"

:loop
minerjmc-windows-x86_64.exe --autotune -o stratum+tcp://solo.ckpool.org:3333 -u YOUR_BTC_ADDRESS -p x
echo Miner stopped. Restarting in 10 seconds... (close this window to quit)
timeout /t 10 /nobreak
goto loop
