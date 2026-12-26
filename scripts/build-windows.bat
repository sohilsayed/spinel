@echo off
REM Build with MSVC (Developer Command Prompt) or MinGW g++
where cl >nul 2>nul
if %ERRORLEVEL% EQU 0 (
    cl /O2 /std:c++17 /EHsc src\spinel.cpp /Fe:spinel.exe ws2_32.lib
    cl /O2 /std:c++17 /EHsc tests\test_core.cpp /Fe:test_core.exe
) else (
    g++ -O3 -std=c++17 -Wall -Wextra src/spinel.cpp -o spinel.exe -lws2_32
    g++ -O2 -std=c++17 -Wall -Wextra tests/test_core.cpp -o test_core.exe
)
echo Built spinel.exe and test_core.exe
test_core.exe
