@echo off
rem ---------------------------------------------------------------
rem  编译并运行 res 里的示例
rem    run.bat          跑全部
rem    run.bat 03       只跑 03 开头的那个
rem ---------------------------------------------------------------
setlocal
cd /d "%~dp0"
if not exist jms.exe ( echo [error] jms.exe missing & exit /b 1 )

set "ONLY=%~1"
set "FAILED=0"

call :step 01_hello
call :step 02_input
call :step 03_branch
call :step 04_switch
call :step 05_loop
call :step 06_string
call :step 07_object
call :step 09_change
call :step 10_lchange
call :step 11_array
call :step 12_const
call :step 13_namespace
call :step 14_alen
call :step 15_protocol
call :step 16_map
call :step 17_wstr
call :step 18_class_logic
call :step 19_logic_fn
call :step 20_iter_for
call :step 21_ns_scope
call :step 22_list
call :step 23_lambda
call :step 24_lambda_share
call :step 25_lambda_multi
call :step 26_closure
call :step 27_closure_cap
call :step 28_gc
call :step 29_new_frag
call :step 30_try
call :step 31_fs
call :step 32_tmpl_field
call :step 33_tmpl_vec
call :step 34_cit
call :step 35_widen
call :step 36_iter_generic
call :step 37_vec_lib
call :step 38_typelist
call :step 39_errkind
call :step 40_wundo
call :lib
call :bundle

echo.
if "%FAILED%"=="1" ( echo SOME EXAMPLES FAILED & exit /b 1 )
echo ALL EXAMPLES OK
exit /b 0

rem ---------------------------------------------------------------
:step
setlocal
set "NAME=%~1"
if not "%ONLY%"=="" (
    echo %NAME% | findstr /b /c:"%ONLY%" >nul || ( endlocal & exit /b 0 )
)
echo.
echo === %NAME% ===
jms.exe build "examples\%NAME%.jms" "examples\%NAME%.msrt" >nul
if errorlevel 1 (
    echo   build FAILED
    endlocal & set "FAILED=1" & exit /b 0
)
jms.exe run "examples\%NAME%.msrt"
if errorlevel 1 ( endlocal & set "FAILED=1" & exit /b 0 )
endlocal
exit /b 0

rem ---------------------------------------------------------------
rem Multi-file output: a folder (IR + class files) and a packed .irp.
rem Both must give the same answer, and the packed form must not be
rem extracted to disk.
:bundle
if not "%ONLY%"=="" exit /b 0
echo.
echo === 39_bundle ===
if exist _bundle rmdir /s /q _bundle
jms.exe -build examples\38_typelist.jms _bundle >nul
if errorlevel 1 ( echo   build bundle FAILED & set "FAILED=1" & exit /b 0 )
if not exist "_bundle\classes\Point.cls" ( echo   class files missing & set "FAILED=1" & exit /b 0 )
jms.exe -run _bundle
if errorlevel 1 ( set "FAILED=1" & exit /b 0 )
jms.exe -pack _bundle _bundle.irp
if errorlevel 1 ( echo   pack FAILED & set "FAILED=1" & exit /b 0 )
jms.exe -run _bundle.irp
if errorlevel 1 ( set "FAILED=1" & exit /b 0 )
exit /b 0

rem ---------------------------------------------------------------
:lib
if not "%ONLY%"=="" exit /b 0
echo.
echo === 08_library ===
jms.exe build examples\08_library\greeter.jms examples\08_library\greeter.mdll --lib >nul
if errorlevel 1 ( echo   build lib FAILED & set "FAILED=1" & exit /b 0 )
jms.exe build examples\08_library\app.jms examples\08_library\app.msrt >nul
if errorlevel 1 ( echo   build app FAILED & set "FAILED=1" & exit /b 0 )
jms.exe run examples\08_library\app.msrt
if errorlevel 1 set "FAILED=1"
exit /b 0
