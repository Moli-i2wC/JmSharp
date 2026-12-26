@echo off
rem ---------------------------------------------------------------
rem  JmSharp v0.6.0-Pre: compile and run the 40 numbered tutorials.
rem    run_examples.bat          run all
rem    run_examples.bat 09       run only tutorials starting with 09
rem ---------------------------------------------------------------
setlocal
cd /d "%~dp0.."
set "JMS=%CD%\bin\jms-win64-msvc.exe"
if not exist "%JMS%" ( echo [error] %JMS% missing & exit /b 1 )
set "ONLY=%~1"
set "FAILED=0"

for %%N in (01_hello 02_input 03_branch 04_switch 05_loop 06_string 07_object 09_change 10_lchange 11_array 12_const 13_namespace 14_alen 15_protocol 16_map 17_wstr 18_class_logic 19_logic_fn 20_iter_for 21_ns_scope 22_list 23_lambda 24_lambda_share 25_lambda_multi 26_closure 27_closure_cap 28_gc 29_new_frag 30_try 31_fs 32_tmpl_field 33_tmpl_vec 34_cit 35_widen 36_iter_generic 37_vec_lib 38_typelist 39_errkind 40_wundo) do call :step %%N

echo.
if "%FAILED%"=="1" ( echo SOME EXAMPLES FAILED & exit /b 1 )
echo ALL TUTORIALS OK
exit /b 0

:step
setlocal
set "NAME=%~1"
if not "%ONLY%"=="" (
    echo %NAME% | findstr /b /c:"%ONLY%" >nul || ( endlocal & exit /b 0 )
)
echo === %NAME% ===
"%JMS%" build "examples\tutorials\%NAME%.jms" "examples\tutorials\%NAME%.msrt" >nul
if errorlevel 1 (
    echo   build FAILED
    endlocal & set "FAILED=1" & exit /b 0
)
"%JMS%" run "examples\tutorials\%NAME%.msrt"
if errorlevel 1 ( endlocal & set "FAILED=1" & exit /b 0 )
endlocal
exit /b 0
