@echo off
rem ---------------------------------------------------------------
rem  JmSharp v0.6.0-Pre: quick self-check + unified benchmark suites.
rem    bench_all.bat            suites (3 rounds)
rem    bench_all.bat 10         suites (10 rounds, JSON -> bench_results.json)
rem ---------------------------------------------------------------
setlocal
cd /d "%~dp0.."
set "JMS=%CD%\bin\jms-win64-msvc.exe"
set "ROUNDS=%~1"
if "%ROUNDS%"=="" set "ROUNDS=3"
if not exist "%JMS%" ( echo [error] %JMS% missing & exit /b 1 )

echo === selftest ===
"%JMS%" selftest || exit /b 1

echo === unified benchmark suites (--rounds=%ROUNDS%) ===
python tests\bench\bench_suites.py --suite=all --rounds=%ROUNDS% --json > bench_results.json
if errorlevel 1 exit /b 1
python -c "import json; d=json.load(open('bench_results.json')); assert d['results']['abi']['parity']; print('abi parity OK; footprint:', d['results']['footprint']['cases']['arith'])"
exit /b 0
