@echo off
setlocal
set "ROOT=%~dp0.."
set "DEST=%LOCALAPPDATA%\spinel\bin"

echo Building spinel.exe...
pushd "%ROOT%"
call scripts\build-windows.bat
if %ERRORLEVEL% NEQ 0 exit /b %ERRORLEVEL%

mkdir "%DEST%" 2>nul
mkdir "%DEST%\worker" 2>nul
mkdir "%DEST%\extractor" 2>nul
if exist "%DEST%\spinel.exe.old" del /F /Q "%DEST%\spinel.exe.old" >nul 2>&1
if exist "%DEST%\spinel.exe" move /Y "%DEST%\spinel.exe" "%DEST%\spinel.exe.old" >nul 2>&1
copy /Y spinel.exe "%DEST%\spinel.exe" >nul
if %ERRORLEVEL% NEQ 0 (
    echo [ERROR] Failed to copy spinel.exe to %DEST%
    popd
    exit /b 1
)
if exist "%DEST%\spinel.exe.old" del /F /Q "%DEST%\spinel.exe.old" >nul 2>&1
copy /Y worker\SpinelWorker.java "%DEST%\worker\SpinelWorker.java" >nul
copy /Y worker\AndroidStubResolver.java "%DEST%\worker\AndroidStubResolver.java" >nul
copy /Y worker\MavenResolver.java "%DEST%\worker\MavenResolver.java" >nul
copy /Y worker\CodegenRunner.java "%DEST%\worker\CodegenRunner.java" >nul
copy /Y worker\GradleTaskRunner.java "%DEST%\worker\GradleTaskRunner.java" >nul
copy /Y worker\AarUnpacker.java "%DEST%\worker\AarUnpacker.java" >nul
copy /Y worker\SqlDelightRunner.java "%DEST%\worker\SqlDelightRunner.java" >nul
copy /Y worker\ManagedTaskRunner.java "%DEST%\worker\ManagedTaskRunner.java" >nul
copy /Y worker\ArchiveOps.java "%DEST%\worker\ArchiveOps.java" >nul
copy /Y worker\SpinelTestRunner.java "%DEST%\worker\SpinelTestRunner.java" >nul
if exist worker\*.class copy /Y worker\*.class "%DEST%\worker\" >nul
popd

powershell -NoProfile -Command "$p=[Environment]::GetEnvironmentVariable('Path','User'); if ($p -notlike '*%DEST%*') { [Environment]::SetEnvironmentVariable('Path', $p + ';%DEST%', 'User'); Write-Host 'Added %DEST% to User PATH (restart terminal to use).' } else { Write-Host '%DEST% already in User PATH.' }"
echo Installed spinel to %DEST%
echo Run 'spinel apk' inside any Android/Kotlin project!
