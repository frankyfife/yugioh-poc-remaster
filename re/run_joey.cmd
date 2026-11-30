@echo off
rem Headless Ghidra analysis + export of joey_pc.exe
set G=D:\ghidra_12.1.4_PUBLIC_20260921\ghidra_12.1.4_PUBLIC
set R=%~dp0
call "%G%\support\analyzeHeadless.bat" "%R%projects" joey -import "D:\Program Files (x86)\Konami\Yu-Gi-Oh! Power of Chaos JOEY THE PASSION\joey_pc.exe" -overwrite -scriptPath "%R%scripts" -postScript ExportAll.java "%R%out\joey" -max-cpu 16 > "%R%out\joey\headless.log" 2>&1
echo EXIT %ERRORLEVEL%
