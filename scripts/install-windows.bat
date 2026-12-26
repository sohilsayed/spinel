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
copy /Y spinel.exe "%DEST%\spinel.exe" >nul
copy /Y worker\SpinelWorker.java "%DEST%\worker\SpinelWorker.java" >nul
copy /Y worker\SpinelTestRunner.java "%DEST%\worker\SpinelTestRunner.java" >nul
if exist worker\*.class copy /Y worker\*.class "%DEST%\worker\" >nul
copy /Y extractor\spinel-extract.gradle.kts "%DEST%\extractor\spinel-extract.gradle.kts" >nul
popd

powershell -NoProfile -Command "$p=[Environment]::GetEnvironmentVariable('Path','User'); if ($p -notlike '*%DEST%*') { [Environment]::SetEnvironmentVariable('Path', $p + ';%DEST%', 'User'); Write-Host 'Added %DEST% to User PATH (restart terminal to use).' } else { Write-Host '%DEST% already in User PATH.' }"
echo Installed spinel to %DEST%
echo Run 'spinel apk' inside any Android/Kotlin project!
