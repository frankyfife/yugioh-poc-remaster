@echo off
rem Builds the native components (32-bit, MSVC). Usage: build.cmd <project>
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul 2>nul || exit /b 1
cd /d "%~dp0%1" || exit /b 1
if not exist out mkdir out
rc /nologo /fo out\version.res ..\common\version.rc || exit /b 1
cl /nologo /LD /O2 /EHsc /MT /W3 /std:c++17 /Fo:out\ /Fe:out\ddraw.dll *.cpp out\version.res /link /DEF:%1.def user32.lib gdi32.lib ole32.lib dxguid.lib %EXTRA_LIBS% || exit /b 1
echo BUILD OK
