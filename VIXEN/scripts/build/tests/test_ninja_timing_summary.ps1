# Get-NinjaTimingSummary on a hand-written .ninja_log: only the last run counts, a multi-output edge counts once.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File test_ninja_timing_summary.ps1
$ErrorActionPreference = 'Stop'
$failures = 0
function Check($label, $actual, $expected) {
    if ($actual -ceq $expected) { Write-Host "PASS $label" }
    else { Write-Host "FAIL $label`n  expected: $expected`n  actual:   $actual"; $script:failures++ }
}
$module = Join-Path $PSScriptRoot '..\NinjaTimingSummary.ps1'
if (-not (Test-Path -LiteralPath $module)) { Write-Host "FAIL the build prints no per-unit timing: $module is missing"; exit 1 }
. $module

$log = Join-Path $env:TEMP "ninja-timing-$PID.log"
try {
    [System.IO.File]::WriteAllLines($log, [string[]]@(
        '# ninja log v7',
        "0`t90000`t1`told-run.obj`ta",
        "0`t10000`t1`tfast.obj`tb",
        "0`t20000`t1`tslow.obj`tc",
        "20000`t40000`t1`ttail.lib`td",
        "20000`t40000`t1`ttail.pdb`td"))
    $s = @(Get-NinjaTimingSummary $log 3 -Top 2 -Slices 4)
    Check 'totals' $s[0] 'timing: units=3 wall=40s unit-seconds=50 average-width=1.3'
    Check 'width over time' $s[1] 'timing: width per tenth of the wall: 2.0 1.0 1.0 1.0'
    Check 'slowest first' ($s[2..3] -join '|' -replace '\s+', ' ') 'timing: 20.0s from 0s slow.obj|timing: 20.0s from 20s tail.lib'
    Check 'bounded by the edge count ninja reported' (@(Get-NinjaTimingSummary $log 1)[0]) 'timing: units=1 wall=40s unit-seconds=20 average-width=0.5'
    Check 'nothing was built' @(Get-NinjaTimingSummary $log 0).Count 0
    Check 'no log' @(Get-NinjaTimingSummary "$log.missing" 3).Count 0
} finally { Remove-Item -LiteralPath $log -ErrorAction SilentlyContinue }
exit $failures
