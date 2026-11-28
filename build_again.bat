@echo off
setlocal
cd /d "%~dp0"

where cl.exe >nul 2>nul || (echo cl.exe not found - use the x64 Native Tools prompt & exit /b 1)
where rc.exe >nul 2>nul || (echo rc.exe not found & exit /b 1)

rem Resources
rc /nologo /fo i_would_do_it_all_over_again.res i_would_do_it_all_over_again.rc
if errorlevel 1 (echo RC FAILED & exit /b 1)

rem DLL and map
cl /nologo /LD /O2 /EHsc /W4 /w14459 i_would_do_it_all_over_again.cpp ^
   i_would_do_it_all_over_again.res ^
   /link /OUT:i_would_do_it_all_over_again.dll /MAP:i_would_do_it_all_over_again.map
if errorlevel 1 (echo BUILD FAILED & exit /b 1)

del /q i_would_do_it_all_over_again.obj i_would_do_it_all_over_again.exp ^
       i_would_do_it_all_over_again.lib i_would_do_it_all_over_again.res 2>nul

echo.
echo Built i_would_do_it_all_over_again.dll
exit /b 0
