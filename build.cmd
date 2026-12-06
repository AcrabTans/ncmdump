@echo off
setlocal
cd /d "%~dp0"
where cl.exe >nul 2>&1
if errorlevel 1 (
    for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        call "%%I\VC\Auxiliary\Build\vcvars64.bat"
    )
)
where cl.exe >nul 2>&1 || exit /b 1
for /f "tokens=2 delims== " %%V in ('findstr /B /C:"version = " Cargo.toml') do set "NCM_PACKAGE_VERSION=%%~V"
if not defined NCM_PACKAGE_VERSION exit /b 1
if not defined CARGO_TARGET_DIR set "CARGO_TARGET_DIR=%CD%\target\package-%NCM_PACKAGE_VERSION%"
cargo build --locked --offline --release || exit /b 1
if not exist dist mkdir dist
copy /y "%CARGO_TARGET_DIR%\release\NcmToMp3.exe" "dist\NcmToMp3-%NCM_PACKAGE_VERSION%.exe" >nul
