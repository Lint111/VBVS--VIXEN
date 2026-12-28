@echo off
REM Builds and starts tools\editor-latency; see its Program.cs. The .NET SDK is the provisioned one (build.bat provision), else PATH.
setlocal EnableExtensions
set "DOTNET_BIN="
if exist "%~dp0..\VIXEN\.win-native-toolchain\dotnet-bin.txt" set /p "DOTNET_BIN="<"%~dp0..\VIXEN\.win-native-toolchain\dotnet-bin.txt"
if defined DOTNET_BIN set "PATH=%DOTNET_BIN%;%PATH%"
dotnet build "%~dp0editor-latency\EditorLatency.csproj" -c Release --nologo -v quiet 1>&2 || exit /b 1
dotnet "%~dp0editor-latency\bin\Release\net8.0\editor-latency.dll" "%~dp0.." %*
exit /b %errorlevel%
