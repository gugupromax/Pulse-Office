@echo off
call "%~dp0scripts\build_workbench.bat" %*
exit /b %errorlevel%
