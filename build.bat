@echo off
rem Запускать из "x86 Native Tools Command Prompt for VS".
rem MinHook (https://github.com/TsudaKageyu/minhook) положить в папку minhook\ рядом:
rem   minhook\include\MinHook.h
rem   minhook\src\*.c  и  minhook\src\hde\hde32.c

cl /nologo /LD /O2 /MT /EHa /std:c++17 /Iminhook\include ^
  fastRADAR.cpp ^
  minhook\src\buffer.c minhook\src\hook.c minhook\src\trampoline.c minhook\src\hde\hde32.c ^
  /Fe:fastRADAR.asi /link /DLL /MACHINE:X86

if exist fastRADAR.asi (echo OK: fastRADAR.asi) else (echo BUILD FAILED)
