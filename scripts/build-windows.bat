@echo off
REM Build with MSVC (Developer Command Prompt) or MinGW g++
where cl >nul 2>nul
if %ERRORLEVEL% EQU 0 (
    cl /O2 /std:c++17 /EHsc src\spinel.cpp /Fe:spinel.exe ws2_32.lib || exit /b 1
    cl /O2 /std:c++17 /EHsc tests\test_core.cpp /Fe:test_core.exe || exit /b 1
) else (
    g++ -O3 -std=c++17 -Wall -Wextra src/spinel.cpp -o spinel.exe -lws2_32 || exit /b 1
    g++ -O2 -std=c++17 -Wall -Wextra tests/test_core.cpp -o test_core.exe || exit /b 1
)
echo Built spinel.exe and test_core.exe
test_core.exe || exit /b 1
if exist tests\MavenResolverTest.java (
    where javac >nul 2>nul
    if %ERRORLEVEL% EQU 0 (
        mkdir "%TEMP%\spinel-java-tests" 2>nul
        javac -d "%TEMP%\spinel-java-tests" worker\MavenResolver.java worker\CodegenRunner.java tests\MavenResolverTest.java || exit /b 1
        java -cp "%TEMP%\spinel-java-tests" MavenResolverTest || exit /b 1
    )
)
