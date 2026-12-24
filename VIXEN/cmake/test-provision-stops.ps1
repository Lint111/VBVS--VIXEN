# Tests that `build.bat provision` stops when a pinned tool is not found, and installs only when asked.
# The real build.bat and provisioner run in a sandbox copy whose tool folders are empty. The only winget.exe
# they can reach is a stub that records its arguments and delivers no package, so no installer can start.
# Run with: powershell.exe -NoProfile -ExecutionPolicy Bypass -File <this file>

$ErrorActionPreference = 'Stop'
$CMakeDir = $PSScriptRoot
$RepoRoot = Split-Path -Parent (Split-Path -Parent $CMakeDir)
$Work = Join-Path ([System.IO.Path]::GetTempPath()) ('vprov-stop-' + [guid]::NewGuid().ToString('N'))
$Failures = 0

function Check([string]$Name, [bool]$Ok, [string]$Output) {
    if ($Ok) { Write-Host "PASS $Name"; return }
    $script:Failures++
    Write-Host "FAIL $Name"
    Write-Host $Output
}

# A fresh sandbox: repository copy, empty Program Files folders, and a PATH of Windows plus the stubs.
function New-Sandbox([string]$Name) {
    $root = Join-Path $Work $Name
    foreach ($dir in 'repo\VIXEN\cmake', 'pf', 'pf86', 'local', 'data', 'bin') {
        New-Item -ItemType Directory -Path (Join-Path $root $dir) -Force | Out-Null
    }
    Copy-Item (Join-Path $RepoRoot 'build.bat') (Join-Path $root 'repo')
    Copy-Item (Join-Path $RepoRoot 'VIXEN\CMakePresets.json') (Join-Path $root 'repo\VIXEN')
    Copy-Item (Join-Path $CMakeDir 'provision-windows-native.ps1') (Join-Path $root 'repo\VIXEN\cmake')
    Copy-Item (Join-Path $CMakeDir 'vulkan-sdk-settings.env') (Join-Path $root 'repo\VIXEN\cmake')
    Copy-Item $Stub (Join-Path $root 'bin\winget.exe')
    return $root
}

function Invoke-Provision([string]$Root, [string]$Arguments) {
    $system = Join-Path $env:SystemRoot 'System32'
    $start = New-Object System.Diagnostics.ProcessStartInfo
    $start.FileName = Join-Path $system 'cmd.exe'
    $start.Arguments = "/d /c call `"$Root\repo\build.bat`" $Arguments 2>&1"
    $start.WorkingDirectory = $Root
    $start.UseShellExecute = $false
    $start.RedirectStandardOutput = $true
    $variables = $start.EnvironmentVariables
    # Windows sets ProgramFiles of a 64-bit process from ProgramW6432.
    $variables['ProgramW6432'] = "$Root\pf"
    $variables['ProgramFiles'] = "$Root\pf"
    $variables['ProgramFiles(x86)'] = "$Root\pf86"
    $variables['LOCALAPPDATA'] = "$Root\local"
    $variables['ProgramData'] = "$Root\data"
    $variables['PATH'] = "$Root\bin;$system;$system\WindowsPowerShell\v1.0"
    $variables['STUB_CALLS'] = "$Root\calls.txt"
    $process = [System.Diagnostics.Process]::Start($start)
    $output = $process.StandardOutput.ReadToEnd()
    $process.WaitForExit()
    $calls = if (Test-Path "$Root\calls.txt") { @(Get-Content "$Root\calls.txt") } else { @() }
    return [pscustomobject]@{ Code = $process.ExitCode; Output = $output; Winget = @($calls -match '^winget ') }
}

New-Item -ItemType Directory -Path $Work | Out-Null
try {
    # Records "<name> <arguments>" and prints <name>.<first argument>.txt from its own folder, if there is one.
    $Stub = Join-Path $Work 'stub.exe'
    Add-Type -OutputAssembly $Stub -OutputType ConsoleApplication -TypeDefinition @'
using System; using System.IO;
public static class Stub { public static int Main(string[] args) {
  string exe = System.Reflection.Assembly.GetExecutingAssembly().Location;
  string name = Path.GetFileNameWithoutExtension(exe);
  File.AppendAllText(Environment.GetEnvironmentVariable("STUB_CALLS"), name + " " + string.Join(" ", args) + Environment.NewLine);
  string answer = Path.Combine(Path.GetDirectoryName(exe), name + "." + (args.Length > 0 ? args[0].TrimStart('-') : "") + ".txt");
  if (File.Exists(answer)) Console.Write(File.ReadAllText(answer));
  return 0; } }
'@

    $run = Invoke-Provision (New-Sandbox 'missing') 'provision'
    Check 'a missing tool stops provisioning with exit code 40' ($run.Code -eq 40) $run.Output
    Check 'nothing is downloaded when a tool is missing' ($run.Winget.Count -eq 0) ($run.Winget -join "`n")
    Check 'the message names each missing tool' (
        $run.Output -match 'not found' -and $run.Output -match '- Git for Windows 2\.' -and
        $run.Output -match '- \.NET SDK 8 8\.0\.428' -and $run.Output -match '- Visual Studio 2022 Build Tools') $run.Output
    Check 'the message gives the install command' ($run.Output -match 'build\.bat" provision install') $run.Output

    $run = Invoke-Provision (New-Sandbox 'install') 'provision install'
    Check 'provision install fetches the missing tool' ($run.Winget.Count -gt 0) $run.Output

    $root = New-Sandbox 'unlisted'
    $vcvars = Join-Path $root 'pf86\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
    $vswhere = Join-Path $root 'pf86\Microsoft Visual Studio\Installer\vswhere.exe'
    New-Item -ItemType File -Path $vcvars -Force | Out-Null
    New-Item -ItemType Directory -Path (Split-Path -Parent $vswhere) -Force | Out-Null
    Copy-Item $Stub $vswhere
    $run = Invoke-Provision $root 'provision'
    Check 'Build Tools that vswhere does not list are reported as a broken lookup' (
        $run.Output -match 'vswhere does not list' -and $run.Output -match 'Setup\\x86\\Microsoft\.VisualStudio\.Setup\.Configuration\.Native\.dll') $run.Output

    Set-Content (Join-Path (Split-Path -Parent $vswhere) 'vswhere.all.txt') 'C:\Other\Visual Studio'
    $run = Invoke-Provision $root 'provision'
    Check 'another listed Visual Studio does not hide the broken lookup' ($run.Output -match 'vswhere does not list') $run.Output

    Remove-Item -LiteralPath $vswhere
    $run = Invoke-Provision $root 'provision'
    Check 'Build Tools without vswhere.exe are reported as a broken lookup' (
        $run.Output -match 'do not reinstall' -and $run.Output -match 'Missing file: .*vswhere\.exe') $run.Output

    $root = New-Sandbox 'dotnet'
    $dotnetDir = Join-Path $root 'pf\dotnet'
    New-Item -ItemType Directory -Path $dotnetDir | Out-Null
    Copy-Item $Stub (Join-Path $dotnetDir 'dotnet.exe')
    Set-Content (Join-Path $dotnetDir 'dotnet.version.txt') '10.0.101'
    Set-Content (Join-Path $dotnetDir 'dotnet.list-sdks.txt') "8.0.428 [C:\sdk]`r`n10.0.101 [C:\sdk]"
    $run = Invoke-Provision $root 'provision'
    Check 'the pinned .NET SDK is found beside a newer one' ($run.Output -match '\.NET SDK 8: 8\.0\.428 present') $run.Output
} finally {
    Remove-Item -LiteralPath $Work -Recurse -Force -ErrorAction SilentlyContinue
}
if ($Failures -gt 0) { Write-Host "$Failures check(s) failed"; exit 1 }
Write-Host 'All checks passed'
exit 0
