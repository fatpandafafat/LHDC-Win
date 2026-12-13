# Pass rotated logs oldest first. Old builds lack a clock: rates assume one second per report.
param([string[]]$Path, [switch]$ByWindow)
$ErrorActionPreference='Stop'
if (!$Path) {
    $log=Join-Path $env:ProgramData 'LHDC-Win/service.jsonl'
    $Path=@("$log.1",$log) | Where-Object { Test-Path -LiteralPath $_ }
    if (!$Path) { throw 'No service logs found' }
}
function P95($values) {
    $sorted=@($values | Where-Object { $null -ne $_ } | Sort-Object)
    if ($sorted.Count) { $sorted[[math]::Ceiling(.95*$sorted.Count)-1] }
}
$rows=[Collections.Generic.List[object]]::new()
$prev=$null
$window=$session=$bad=0
$mtu=$rate=$null
foreach ($file in $Path) {
    $stream=[IO.File]::Open((Resolve-Path -LiteralPath $file).Path,'Open','Read','ReadWrite, Delete')
    $reader=[IO.StreamReader]::new($stream)
    try {
    while ($null -ne ($line=$reader.ReadLine())) {
        try { $r=ConvertFrom-Json -InputObject $line -ErrorAction Stop }
        catch { $bad++; $prev=$null; continue }
        switch ($r.event) {
            'media_channel_open' { $mtu=$r.out_mtu; $rate=$prev=$null }
            'direct_audio_started' { $session++; $rate=$r.sample_rate; $prev=$null }
            'codec_bitrate_changed' { $prev=$null }
            'direct_audio_stopped' { $mtu=$rate=$prev=$null }
        }
        if ($r.event -ne 'direct_audio_progress') { continue }
        if ($r.out_mtu) { $mtu=$r.out_mtu }
        if ($r.sample_rate) { $rate=$r.sample_rate }
        $p=$prev
        $prev=$r
        if (!$p -or !$r.kbps -or $p.kbps -ne $r.kbps -or $p.queue_limit_ms -ne $r.queue_limit_ms -or
            $p.sample_rate -ne $r.sample_rate -or $p.out_mtu -ne $r.out_mtu -or
            ($null -eq $p.stream_us) -ne ($null -eq $r.stream_us)) { $window++; continue }
        $valid=$true
        foreach ($k in 'packets','bytes','nonzero_blocks','dropped_bytes_total','overrun_recoveries','latency_recoveries') {
            if ($null -eq $p.$k -or $null -eq $r.$k -or $r.$k -lt $p.$k) { $valid=$false; break }
        }
        $estimated=$null -eq $r.stream_us
        $dt=if ($estimated) { 1.0 } else { ($r.stream_us-$p.stream_us)/1e6 }
        $n=$r.packets-$p.packets
        $b=$r.bytes-$p.bytes
        if (!$valid -or $dt -le 0 -or $n -le 0 -or $b -le 14*$n -or $r.nonzero_blocks -eq $p.nonzero_blocks) { $window++; continue }
        $rows.Add([pscustomobject]@{
            Session=$session; Window=$window; Hz=$rate; MTU=$mtu; Limit=$r.queue_limit_ms; Kbps=$r.kbps; Estimated=$estimated
            Seconds=$dt; Packets=$n; Bytes=$b; Queue=$r.queue_ms
            Frames=if ($null -ne $p.frames -and $r.frames -ge $p.frames) { $r.frames-$p.frames }
            BrbMs=if ($r.link_known -ne $false -and $r.brb_last_latency_us -gt 0) { $r.brb_last_latency_us/1000 }
            Busy=if ($null -ne $r.pending_age_us) { [int]($r.pending_age_us -ge 40000) }
            Dropped=$r.dropped_bytes_total-$p.dropped_bytes_total
            Recoveries=$r.overrun_recoveries-$p.overrun_recoveries+$r.latency_recoveries-$p.latency_recoveries
        })
    }
    } finally { $reader.Dispose() }
}
if ($bad) { Write-Warning "Skipped $bad invalid JSON lines" }
$keys=@('Hz','MTU','Limit','Kbps','Estimated')
if ($ByWindow) { $keys+='Session','Window' }
foreach ($group in ($rows | Group-Object -Property $keys)) {
    $g=$group.Group
    $first=$g[0]
    $s=($g | Measure-Object Seconds -Sum).Sum
    $n=($g | Measure-Object Packets -Sum).Sum
    $b=($g | Measure-Object Bytes -Sum).Sum
    $busy=$g.Busy | Where-Object { $null -ne $_ } | Measure-Object -Average
    [pscustomobject]@{
        Hz=$first.Hz; MTU=$first.MTU; Limit=$first.Limit; Kbps=$first.Kbps; Estimated=$first.Estimated
        Intervals=$g.Count; Seconds=[math]::Round($s,3); PPS=[math]::Round($n/$s,2)
        PacketBytes=[math]::Round($b/$n,2); PayloadKbps=[math]::Round(($b-14*$n)*.008/$s,2)
        FramesPerPacket=if ($g.Frames -notcontains $null) { [math]::Round(($g | Measure-Object Frames -Sum).Sum/$n,3) }
        BusyPct=if ($busy.Count) { [math]::Round(100*$busy.Average,2) }
        QueueP95Ms=P95 $g.Queue; LastBrbP95Ms=P95 $g.BrbMs
        DroppedBytes=($g | Measure-Object Dropped -Sum).Sum; Recoveries=($g | Measure-Object Recoveries -Sum).Sum
        Session=if ($ByWindow) { $first.Session }; Window=if ($ByWindow) { $first.Window }
    }
}
