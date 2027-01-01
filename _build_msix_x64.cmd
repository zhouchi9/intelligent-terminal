@echo offr
cd /d "%~dp0"r
r
rem Resolve MSBuild robustly instead of hard-coding one VS edition/drive:r
rem   1. honor an externally supplied MSBUILD env var (CI / custom installs);r
rem   2. otherwise locate it via vswhere, which works across Community /r
rem      Professional / Enterprise / Build Tools and non-default install drives.r
rem The value is stored UNQUOTED and quoted at each call site below.r
rem Guard the vswhere call with `if exist`: on minimal/custom installs thatr
rem lack vswhere.exe, calling it would print a confusing error and leaver
rem MSBUILD unset; skipping it lets the clear message below handle the case.r
if not defined MSBUILD (r
    if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (r
        for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do set "MSBUILD=%%i"r
    )r
)r
if not defined MSBUILD (r
    echo Could not locate MSBuild. Install the "MSBuild" VS component, or set the MSBUILD env var to your MSBuild.exe path.r
    exit /b 1r
)r
rem Strip any surrounding/literal quotes a caller may have baked into ther
rem MSBUILD env var (e.g. set MSBUILD="C:\...\MSBuild.exe"). A path can'tr
rem contain a double-quote, so dropping them all is safe — and it stops ther
rem existence check and the quoted call sites below from seeing doubledr
rem quotes (`""C:\...""`), which would spuriously fail.r
set MSBUILD=%MSBUILD:"=%r
if not exist "%MSBUILD%" (r
    echo MSBUILD points to a missing file: "%MSBUILD%"r
    exit /b 1r
)r
r
set SOLUTION_DIR=%CD%\r
set COMMON=/p:Platform=x64 /p:Configuration=Release /p:WindowsTerminalBranding=Dev /p:SolutionDir=%SOLUTION_DIR% /m /nologor
r
rem Wipe the wapproj's Release intermediates so glob-based Content itemsr
rem (like wt-agent-hooks\**) get re-evaluated. Without this, an incrementalr
rem MSIX build keeps the cached file list and silently drops freshly-addedr
rem files from the package.r
if exist "src\cascadia\CascadiaPackage\obj\x64\Release" rmdir /s /q "src\cascadia\CascadiaPackage\obj\x64\Release"r
if exist "src\cascadia\CascadiaPackage\bin\x64\Release\AppX" rmdir /s /q "src\cascadia\CascadiaPackage\bin\x64\Release\AppX"r
r
rem Build Settings Model first. Its winmd is the source-of-truth for ther
rem Profile / Globals WinRT projection. If we don't pin its build aheadr
rem of consumer projects, cppwinrt can scan a stale older winmd elsewherer
rem and generate consumer projections missing newer members (e.g.r
rem DragDropDelimiter), producing C2039 in TerminalSettingsAppAdapterLib.r
"%MSBUILD%" src\cascadia\TerminalSettingsModel\Microsoft.Terminal.Settings.ModelLib.vcxproj %COMMON% >> _build_msix_x64.log 2>&1r
if %ERRORLEVEL% NEQ 0 (r
    echo Settings Model build failed: %ERRORLEVEL%r
    exit /b %ERRORLEVEL%r
)r
r
rem Build Settings Editor next (generates XBF files)r
"%MSBUILD%" src\cascadia\TerminalSettingsEditor\Microsoft.Terminal.Settings.Editor.vcxproj %COMMON% >> _build_msix_x64.log 2>&1r
if %ERRORLEVEL% NEQ 0 (r
    echo Settings Editor build failed: %ERRORLEVEL%r
    exit /b %ERRORLEVEL%r
)r
r
rem Now build the full packager
"%MSBUILD%" src\cascadia\CascadiaPackage\CascadiaPackage.wapproj %COMMON% /p:GenerateAppxPackageOnBuild=true /p:AppxBundle=Never >> _build_msix_x64.log 2>&1r
set BUILD_EXIT=%ERRORLEVEL%r
echo Exit code: %BUILD_EXIT%r
exit /b %BUILD_EXIT%r
