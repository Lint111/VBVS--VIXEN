# Explains where a finished ninja build spent its time, from the .ninja_log ninja already keeps: the
# unit-seconds, the average build width, the width over time (a serial tail shows as a falling end) and
# the slowest units. Without it a slow queued build leaves only a list of [n/m] lines behind.

# The edges of the last run in the log. Ninja appends an edge when it finishes, with start/end in ms
# since the run began, so within one run the end times never fall; $MaxEdges (ninja's own count of the
# finished edges) bounds the walk when the run before it happened to end early. An edge with several
# outputs has one line per output and counts once.
function Get-NinjaRunEdges([string]$NinjaLog, [int]$MaxEdges) {
    $edges = New-Object System.Collections.Generic.List[object]
    $lines = [System.IO.File]::ReadAllLines($NinjaLog)
    $seen = @{}
    $nextEnd = [long]::MaxValue
    for ($i = $lines.Length - 1; $i -ge 0; $i--) {
        $f = $lines[$i].Split("`t")
        if ($f.Length -lt 5) { continue }
        $start = [long]$f[0]; $end = [long]$f[1]
        if ($end -gt $nextEnd) { break }
        $nextEnd = $end
        $key = "$start $end $($f[4])"
        if ($seen.ContainsKey($key)) { $seen[$key].Output = $f[3]; continue }  # name it by its first output
        if ($edges.Count -ge $MaxEdges) { break }
        $seen[$key] = [pscustomobject]@{ Start = $start; End = $end; Output = $f[3] }
        $edges.Add($seen[$key])
    }
    return , $edges
}

function Get-NinjaTimingSummary([string]$NinjaLog, [int]$MaxEdges, [int]$Top = 10, [int]$Slices = 10) {
    if ($MaxEdges -le 0 -or -not (Test-Path -LiteralPath $NinjaLog)) { return @() }
    $edges = Get-NinjaRunEdges $NinjaLog $MaxEdges
    if ($edges.Count -eq 0) { return @() }
    $wall = [Math]::Max(1, ($edges | Measure-Object End -Maximum).Maximum)
    $slice = $wall / $Slices
    $busy = New-Object double[] $Slices
    $total = 0.0
    foreach ($e in $edges) {
        $total += $e.End - $e.Start
        for ($s = 0; $s -lt $Slices; $s++) {
            $busy[$s] += [Math]::Max(0, [Math]::Min($e.End, ($s + 1) * $slice) - [Math]::Max($e.Start, $s * $slice))
        }
    }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $out = @(
        [string]::Format($inv, 'timing: units={0} wall={1:0}s unit-seconds={2:0} average-width={3:0.0}', $edges.Count, $wall / 1000, $total / 1000, $total / $wall)
        'timing: width per tenth of the wall: ' + (($busy | ForEach-Object { ($_ / $slice).ToString('0.0', $inv) }) -join ' ')
    )
    foreach ($e in ($edges | Sort-Object { $_.End - $_.Start } -Descending | Select-Object -First $Top)) {
        $out += [string]::Format($inv, 'timing: {0,7:0.0}s from {1,6:0}s {2}', ($e.End - $e.Start) / 1000, $e.Start / 1000, $e.Output)
    }
    return $out
}
