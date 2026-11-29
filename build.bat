@echo off
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH (
    echo Could not locate Visual Studio.
    exit /b 1
)

call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

pushd "%~dp0"
if not exist build mkdir build
rem /O2 matches build.sh: an unoptimized compiler is about four times slower
rem on the front end (parsing, semantic analysis, compile-time evaluation).
cl /nologo /std:c++17 /EHsc /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /Isrc /Ivendor\llvm\include src\*.cpp /Fe:build\dai.exe /Fo:build\ vendor\llvm\lib\LLVM-C.lib Advapi32.lib /link /STACK:33554432 %*
set "RESULT=%errorlevel%"
if exist vendor\llvm\bin\LLVM-C.dll copy /y vendor\llvm\bin\LLVM-C.dll build\ >nul
if exist vendor\llvm\bin\lld-link.exe copy /y vendor\llvm\bin\lld-link.exe build\ >nul
if %RESULT%==0 (
    rem The runtime object linked into user executables uses the static CRT so
    rem those executables do not need the Visual C++ redistributable.
    cl /nologo /std:c++17 /EHsc /O2 /MT /D_CRT_SECURE_NO_WARNINGS /DDAI_RUNTIME_OBJECT /Isrc src\runtime.cpp /Fo:build\runtime.obj /c >nul
    if errorlevel 1 set "RESULT=1"
    rem "#library,no_dll" archives are commonly built against the dynamic CRT,
    rem so a second runtime object with the same CRT model is needed for them.
    cl /nologo /std:c++17 /EHsc /O2 /MD /D_CRT_SECURE_NO_WARNINGS /DDAI_RUNTIME_OBJECT /Isrc src\runtime.cpp /Fo:build\runtime_md.obj /c >nul
    if errorlevel 1 set "RESULT=1"
)
if %RESULT%==0 (
    rem Ship the link-time libraries with the compiler so that linking a program
    rem needs neither Visual Studio nor the Windows SDK installed: the CRT
    rem archives come from the VC tools and the system import libraries
    rem (kernel32.lib, ...) from the Windows SDK. "dai.exe" prefers
    rem build\libs\win64, then ..\libs\win64, then an installed toolchain.
    if not exist "%~dp0libs\win64" mkdir "%~dp0libs\win64"
    for %%l in (libcmt.lib libvcruntime.lib vcruntime.lib oldnames.lib legacy_stdio_definitions.lib legacy_stdio_wide_specifiers.lib msvcrt.lib) do if exist "%VCToolsInstallDir%lib\x64\%%l" copy /y "%VCToolsInstallDir%lib\x64\%%l" "%~dp0libs\win64" >nul
    for %%l in (libucrt.lib libucrtbase.lib ucrt.lib) do if exist "%WindowsSdkDir%Lib\%WindowsSDKLibVersion%ucrt\x64\%%l" copy /y "%WindowsSdkDir%Lib\%WindowsSDKLibVersion%ucrt\x64\%%l" "%~dp0libs\win64" >nul
    for %%l in (Advapi32.lib bcrypt.lib comctl32.lib comdlg32.lib crypt32.lib d3d11.lib d3d12.lib d3dcompiler.lib DbgHelp.lib Dwmapi.lib dxgi.lib dxcompiler.lib gdi32.lib imm32.lib kernel32.lib ntdll.lib ole32.lib oleaut32.lib opengl32.lib propsys.lib runtimeobject.lib setupapi.lib shcore.lib shell32.lib Shlwapi.lib user32.lib userenv.lib uuid.lib version.lib vulkan-1.lib winmm.lib winhttp.lib windowscodecs.lib ws2_32.lib) do if exist "%WindowsSdkDir%Lib\%WindowsSDKLibVersion%um\x64\%%l" copy /y "%WindowsSdkDir%Lib\%WindowsSDKLibVersion%um\x64\%%l" "%~dp0libs\win64" >nul
)
popd
exit /b %RESULT%
