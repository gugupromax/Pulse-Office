@echo off
setlocal
cd /d "%~dp0.."
set "WB_BUILD=build-workbench"
if /i "%~1"=="/skipbuild" goto pack
call "%~dp0vcvars.bat" x64 || exit /b 1
cmake -S . -B "%WB_BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DPULSE_WIN81_CANDIDATE=OFF -DPULSE_WITH_LUMATEXT=ON -DPULSE_WITH_SELFTEST=OFF -DPULSE_WITH_TEST_HOOKS=OFF -DPULSE_UPDATE_MANIFEST_URL= -DPULSE_UPDATE_PUBLIC_KEY_HEX= || exit /b 1
cmake --build "%WB_BUILD%" --parallel 4 --target pulse_package || exit /b 1
if /i "%~1"=="/buildonly" exit /b 0
:pack
call "%~dp0pack_setup.bat" "%WB_BUILD%" windows
exit /b %errorlevel%
