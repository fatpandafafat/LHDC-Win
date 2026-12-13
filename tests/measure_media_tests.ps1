$ErrorActionPreference='Stop'
$logs=@([IO.Path]::GetTempFileName(),[IO.Path]::GetTempFileName())
function Sample($i,$active,$loss) {
    @{event='direct_audio_progress'; packets=200*$i; bytes=128000*$i; frames=200*$i
      stream_us=1250000*$i; nonzero_blocks=$active; kbps=1000; dropped_bytes_total=$loss
      overrun_recoveries=0; latency_recoveries=$loss; pending_age_us=40000} | ConvertTo-Json -Compress
}
try {
    @('{"event":"media_channel_open","out_mtu":679}', '{"event":"direct_audio_started","sample_rate":48000}', (Sample 1 1 0)) | Set-Content $logs[0]
    @((Sample 2 2 1),(Sample 3 2 2),'{"event":"codec_bitrate_changed"}',(Sample 4 3 3),'{bad',(Sample 5 4 4),(Sample 1 1 0),(Sample 2 2 0)) | Set-Content $logs[1]
    $r=@(& "$PSScriptRoot/../scripts/Measure-Media.ps1" -Path $logs -ByWindow)
    if ($r.Count -ne 2 -or $r[0].PPS -ne 160 -or $r[0].PayloadKbps -ne 801.28 -or $r[0].FramesPerPacket -ne 1 -or
        $r[0].MTU -ne 679 -or $r[0].BusyPct -ne 100 -or $r[0].Recoveries -ne 1 -or $r[1].DroppedBytes -ne 0) { throw 'Media window regression' }
    'Media windows passed'
} finally { Remove-Item -LiteralPath $logs }
