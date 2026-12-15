@echo off
REM Ultra Lightweight Screen Recorder - Build Script
REM Usage: build.bat [debug|release|analyze|test]
REM   build.bat         - Release build (optimized)
REM   build.bat debug   - Debug build (symbols, no optimization)
REM   build.bat release - Release build (explicit)
REM   build.bat analyze - Static analysis build (requires VS Enterprise or additional tools)
REM   build.bat test    - Compile and run the CPU test exe

setlocal enabledelayedexpansion

REM Check for build type flag
set BUILD_TYPE=release
if /i "%1"=="debug" set BUILD_TYPE=debug
if /i "%1"=="analyze" set BUILD_TYPE=analyze

REM Check if MSVC is already in PATH (e.g., from GitHub Actions ilammy/msvc-dev-cmd)
where cl.exe >nul 2>&1
if %ERRORLEVEL%==0 (
    echo MSVC already in PATH, skipping vcvars setup
    goto :build
)

REM Find Visual Studio
if exist "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" (
    call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
    call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
) else if exist "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
    call "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
) else if exist "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars64.bat" (
    call "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
) else if exist "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
    call "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
) else (
    echo.
    echo Error: Visual Studio Build Tools not found.
    echo.
    set /p INSTALL_VS="Would you like to install VS Build Tools via winget? [Y/n]: "
    if /i "!INSTALL_VS!"=="n" (
        echo.
        echo To install manually, run:
        echo   winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --quiet"
        echo.
        exit /b 1
    )
    echo.
    echo Installing Visual Studio 2022 Build Tools...
    winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --quiet"
    if %ERRORLEVEL% neq 0 (
        echo.
        echo Installation failed. Please install manually from:
        echo   https://visualstudio.microsoft.com/visual-cpp-build-tools/
        exit /b 1
    )
    echo.
    echo Build Tools installed. Please restart your terminal and run build.bat again.
    exit /b 0
)

:build

REM Create output directory
if not exist "bin" mkdir bin

if /i "%1"=="test" goto :unit_tests

REM Compile resource file (icon)
rc.exe /nologo /fo "bin\lwsr.res" "src\lwsr.rc"

REM Source files (single source of truth)
set SOURCES=src\main.c src\config.c src\capture.c src\recording.c src\overlay.c src\settings_dialog.c src\action_toolbar.c src\border.c src\replay_buffer.c src\nvenc_encoder.c src\frame_buffer.c src\mp4_muxer.c src\util.c src\logger.c src\audio_device.c src\audio_capture.c src\aac_encoder.c src\gpu_converter.c src\crash_handler.c src\gdiplus_api.c src\leak_tracker.c src\ui_draw.c src\tray_icon.c src\layered_window.c src\markers.c src\kill_feed_sampler.c src\debug_console.c src\game_profile.c src\notice.c src\clip_request.c

REM Resource file
set RESOURCES=bin\lwsr.res

REM Libraries
set LIBS=user32.lib gdi32.lib d3d11.lib dxgi.lib mfplat.lib mfreadwrite.lib mfuuid.lib ole32.lib shell32.lib comdlg32.lib comctl32.lib dwmapi.lib winmm.lib propsys.lib oleaut32.lib strmiids.lib

REM ============================================================================
REM WARNING FLAGS DOCUMENTATION
REM ============================================================================
REM   /W4   - Maximum warning level (all actionable warnings)
REM   /WX   - Treat warnings as errors (zero tolerance for warnings)
REM
REM INTENTIONAL SUPPRESSIONS:
REM   /wd4201 - "nonstandard extension used: nameless struct/union"
REM             Reason: Windows SDK headers (dxgi.h, d3d11.h, etc.) use nameless
REM             structs extensively in DXGI_OUTPUT_DESC, DXGI_ADAPTER_DESC, etc.
REM             This is a Microsoft extension widely used in Win32 programming.
REM             Suppressing this is standard practice for Windows GUI/graphics apps.
REM
REM STATIC ANALYSIS (/analyze):
REM   The 'analyze' build target runs MSVC static analysis which reports deeper
REM   issues like potential null dereferences, uninitialized memory, and thread
REM   safety concerns. These are not treated as errors (/analyze:WX-) since some
REM   findings may be false positives or require extensive refactoring to fix.
REM ============================================================================

if "%BUILD_TYPE%"=="debug" (
    echo Building Lightweight Screen Recorder [DEBUG]...
    cl.exe /nologo /Od /Zi /MDd ^
        /W4 /WX /wd4201 ^
        /D "DEBUG" /D "_DEBUG" /D "WIN32" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" /D "NVENCAPI=__stdcall" ^
        /Fe"bin\lwsr.exe" ^
        /Fd"bin\lwsr.pdb" ^
        /Fo"bin\\" ^
        %SOURCES% ^
        /link /DEBUG /SUBSYSTEM:WINDOWS ^
        %LIBS% %RESOURCES%
) else if "%BUILD_TYPE%"=="analyze" (
    echo Building Lightweight Screen Recorder [STATIC ANALYSIS]...
    echo NOTE: /analyze requires VS Enterprise or additional tooling. This build may fail if unavailable.
    cl.exe /nologo /Od /Zi /MDd ^
        /W4 /WX /wd4201 /analyze /analyze:WX- ^
        /D "DEBUG" /D "_DEBUG" /D "WIN32" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" /D "NVENCAPI=__stdcall" ^
        /Fe"bin\lwsr.exe" ^
        /Fd"bin\lwsr.pdb" ^
        /Fo"bin\\" ^
        %SOURCES% ^
        /link /DEBUG /SUBSYSTEM:WINDOWS ^
        %LIBS% %RESOURCES%
) else (
    echo Building Lightweight Screen Recorder [RELEASE]...
    cl.exe /nologo /O2 /GL /MD ^
        /W4 /WX /wd4201 ^
        /D "NDEBUG" /D "WIN32" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" /D "NVENCAPI=__stdcall" ^
        /Fe"bin\lwsr.exe" ^
        /Fo"bin\\" ^
        %SOURCES% ^
        /link /SUBSYSTEM:WINDOWS /LTCG /OPT:REF /OPT:ICF ^
        %LIBS% %RESOURCES%
)

if %ERRORLEVEL% neq 0 (
    echo Build failed!
    exit /b 1
)

REM Auto-clip loads profiles from bin\games and templates from bin\static
xcopy /E /I /Y /Q games bin\games >nul
xcopy /E /I /Y /Q static\marathon bin\static\marathon >nul

REM Clean up intermediate files
del bin\*.obj >nul 2>&1
del bin\lwsr.res >nul 2>&1
del bin\*.nativecodeanalysis.xml >nul 2>&1

echo.
echo Build successful! Output: bin\lwsr.exe [%BUILD_TYPE%]
echo.
echo Usage:
echo   - Run lwsr.exe to start recording
echo   - Run lwsr.exe again (or press your macro key) to stop recording
echo   - ESC to cancel selection
echo.

endlocal
exit /b 0

:unit_tests
REM Config_Load and GameProfile_LoadCatalog name lwsr_config.ini from the exe
REM directory. bin\ already holds the owner's copy, so the exe in bin\ is not
REM the process that runs. A copy runs from a folder that holds only fixtures.
echo Building unit tests...
if not exist "bin\test" mkdir "bin\test"
cl.exe /nologo /Od /Zi /MDd ^
    /W4 /WX /wd4201 ^
    /D "WIN32" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" ^
    /I "src" ^
    /Fe"bin\lwsr_tests.exe" ^
    /Fd"bin\lwsr_tests.pdb" ^
    /Fo"bin\test\\" ^
    tests\test_main.c src\util.c src\config.c src\markers.c src\game_profile.c src\logger.c ^
    src\frame_buffer.c src\leak_tracker.c src\clip_request.c ^
    /link /DEBUG /SUBSYSTEM:CONSOLE ^
    user32.lib shell32.lib ole32.lib psapi.lib
if errorlevel 1 (
    echo Test build failed!
    endlocal
    exit /b 1
)

if exist "bin\lwsr_tests_sandbox" rmdir /s /q "bin\lwsr_tests_sandbox"
mkdir "bin\lwsr_tests_sandbox"
mkdir "bin\lwsr_tests_sandbox\games"
copy /Y "bin\lwsr_tests.exe" "bin\lwsr_tests_sandbox\lwsr_tests.exe" >nul
if errorlevel 1 (
    echo Failed to stage the test exe.
    endlocal
    exit /b 1
)
REM Source name is config.ini. The basename lwsr_config.ini is gitignored.
copy /Y "tests\fixtures\config.ini" "bin\lwsr_tests_sandbox\lwsr_config.ini" >nul
if errorlevel 1 (
    echo Failed to stage the config fixture.
    endlocal
    exit /b 1
)
copy /Y "tests\fixtures\games\*.ini" "bin\lwsr_tests_sandbox\games\" >nul
if errorlevel 1 (
    echo Failed to stage game-profile fixtures.
    endlocal
    exit /b 1
)
echo sandbox> "bin\lwsr_tests_sandbox\LWSR_TEST_SANDBOX"

echo Running bin\lwsr_tests_sandbox\lwsr_tests.exe
"bin\lwsr_tests_sandbox\lwsr_tests.exe"
set TEST_EXIT=%ERRORLEVEL%
endlocal & exit /b %TEST_EXIT%
