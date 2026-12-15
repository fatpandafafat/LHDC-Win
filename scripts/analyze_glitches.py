"""Summarize LHDC service playback sessions and the context of every audio dropout.

Reads the service log (one JSON event per line), splits it into playback
sessions at each ``direct_audio_started`` event and prints, per session:

- duration, packet rate, dropout (recovery) count and rate, discarded audio;
- queue depth and driver in-flight distribution;
- the session maxima of the media-thread timings;
- for the first dropouts, the last few one-second reports before each one.

Usage:
    python scripts/analyze_glitches.py [LOG] [SESSIONS]

LOG defaults to C:/ProgramData/LHDC-Win/service.jsonl; SESSIONS is how many of
the most recent sessions to show (default 6). Rotated logs (service.jsonl.1)
can be passed as LOG. Sessions shorter than 5 reports are skipped.
"""
import json
import sys

DEFAULT_LOG = "C:/ProgramData/LHDC-Win/service.jsonl"
MAX_DROPOUTS_SHOWN = 12


def sessions_from(path):
    sessions, current = [], None
    with open(path, encoding="utf-8", errors="replace") as log:
        for line in log:
            try:
                event = json.loads(line)
            except ValueError:
                continue
            name = event.get("event")
            if name == "direct_audio_started":
                current = {"start": event, "progress": []}
                sessions.append(current)
            elif current is not None and name == "direct_audio_progress":
                current["progress"].append(event)
    return sessions


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * fraction))]


def distribution(values):
    return {value: values.count(value) for value in sorted(set(values))}


def recoveries(report):
    return report["latency_recoveries"] + report["overrun_recoveries"]


def summarize(session):
    reports, start = session["progress"], session["start"]
    if len(reports) < 5:
        return
    first, last = reports[0], reports[-1]
    seconds = (last["stream_us"] - first["stream_us"]) / 1e6
    if seconds <= 0:
        return
    total = recoveries(last)
    pcm_bytes_per_ms = start["sample_rate"] * 2 * (start["bits"] // 8) / 1000
    print(f"session kbps={start.get('kbps')} ceiling={start.get('ceiling_kbps')} adaptive={start.get('adaptive_bitrate')} "
          f"duration={seconds:.0f}s packets/s={(last['packets'] - first['packets']) / seconds:.1f} "
          f"recoveries={total} per_min={total / seconds * 60:.2f} "
          f"discarded_ms={last['discarded_pcm_bytes_total'] / pcm_bytes_per_ms:.0f} send_stalls={last['send_stalls']}")
    print("   kbps:", distribution([report["kbps"] for report in reports]))
    if "pressure_episodes" in last:
        print(f"   pressure episodes={last['pressure_episodes']} blocked_packets={last.get('window_blocked_packets', 0)} "
              f"late_packets={last.get('late_packets', 0)} soft_trims={last.get('pcm_soft_trims', 0)} "
              f"deep_trims={last.get('pcm_deep_trims', 0)} "
              f"max_submit_gap_ms={max(r.get('window_submit_gap_us', 0) for r in reports) / 1000:.1f}")
    queue = [report["queue_ms"] for report in reports]
    age = [report["pending_age_us"] / 1000 for report in reports]
    print(f"   queue_ms p50={percentile(queue, .5):.0f} p95={percentile(queue, .95):.0f} max={max(queue):.0f}; "
          f"pending_age p95={percentile(age, .95):.0f} ms; driver_pending={distribution([r['driver_pending'] for r in reports])}")
    ms = lambda key: last.get(key, 0) / 1000
    print(f"   max: send={ms('max_send_us'):.0f}ms report={ms('max_report_us'):.0f}ms log={ms('max_log_us'):.0f}ms "
          f"profile={ms('max_profile_us'):.0f}ms hfp_poll={ms('max_hfp_check_us'):.0f}ms "
          f"link_query(bg)={ms('max_link_query_us'):.0f}ms brb={ms('brb_max_latency_us'):.0f}ms "
          f"pending_age={ms('max_pending_age_us'):.0f}ms")
    shown, previous = 0, None
    for index, report in enumerate(reports):
        count = recoveries(report)
        if previous is not None and count > previous and shown < MAX_DROPOUTS_SHOWN:
            context = reports[max(0, index - 3):index + 1]
            rates = [b["packets"] - a["packets"] for a, b in zip(context, context[1:])]
            print("   dropout @%4ds +%d queue=%s pending=%s age_ms=%s brb_last_ms=%s packets/s=%s" % (
                (report["stream_us"] - first["stream_us"]) // 1_000_000, count - previous,
                [round(c["queue_ms"]) for c in context], [c["driver_pending"] for c in context],
                [round(c["pending_age_us"] / 1000) for c in context],
                [round(c["brb_last_latency_us"] / 1000) for c in context], rates))
            shown += 1
        previous = count


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_LOG
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    sessions = sessions_from(path)
    for session in sessions[-count:] if count > 0 else sessions:
        summarize(session)


if __name__ == "__main__":
    main()
