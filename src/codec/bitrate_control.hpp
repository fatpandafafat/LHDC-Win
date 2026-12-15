#pragma once
#include "profile.hpp"
#include <array>
#include <cstdint>
#include <vector>
namespace lhdc {
// The caller applies changes only after the encoder has emitted a whole packet.
//
// The controller keeps the stream at the rate the user chose and gives up as
// little of it as it can:
// - Congestion is send backlog, a PCM queue that is growing, lost PCM or a
//   queue about to overflow. A queue that is merely deep but steady is not
//   congestion: the sender paces in real time, so a backlog left by an earlier
//   stall never drains on its own, and treating it as congestion kept the
//   ladder at 400 kbps for minutes on a clean link.
// - Severe backlog with rising PCM skips equal-packet-rate steps. For
//   milder pressure, take one step. When congestion goes on after the
//   step has settled, the ladder goes straight to the highest rate that sends
//   fewer packets, because the radio is limited by packets per second and the
//   steps in between send as many packets as the rate that failed.
// - A level that sends no fewer packets than any level below it gives way only
//   to repeated close failures.
// - Raises go one step at a time after a short clean run, and every raise is on
//   probation. A failed probe doubles the wait before that level is tried again.
class BitrateControl {
public:
    enum class Reason { none,backlog,queue_growth,overflow,loss,probe_failed,raise };
    // payload_mtu is the media payload the encoder may fill per packet. When it
    // is known, the ladder knows how many frames each level packs into one
    // packet, so it can tell which steps actually lower the packet rate.
    BitrateControl(Profile ceiling,bool adaptive,std::uint64_t now_ms=0,std::uint32_t payload_mtu=0);
    std::uint32_t bitrate() const { return levels_[index_]; }
    std::uint32_t observe(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,double pending_ms);
    // Why the last change of bitrate() happened.
    Reason reason() const { return reason_; }
    // Called only between whole packets, before encoding can block on a full send window.
    std::uint32_t before_packet(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,
                                double pending_ms,bool near_full);
    // Snapshot cumulative loss when resuming or changing settings.
    void reset_observations(std::uint64_t now_ms,std::uint64_t dropped_bytes);
    static const char* name(Reason reason);
private:
    // True when moving from level-1 up to level packs fewer frames per packet,
    // i.e. the step raises the packet rate on the air.
    bool costlier(std::size_t level) const { return level>0 && frames_per_packet_[level]<frames_per_packet_[level-1]; }
    // The highest level below index that sends fewer packets per second, or
    // index itself when there is none.
    std::size_t cheaper_level(std::size_t index) const;
    void leave(std::uint64_t now_ms,std::size_t target);
    void moved(std::uint64_t now_ms,Reason reason);
    std::vector<std::uint32_t> levels_;
    std::vector<unsigned> frames_per_packet_;
    std::vector<std::uint64_t> retry_after_,retry_delay_;
    bool mtu_known_=false;
    std::size_t index_=0;
    unsigned floor_hits_=0;
    std::uint64_t last_floor_hit_=0;
    std::uint64_t last_sample_,stable_since_,entered_at_,last_dropped_=0;
    // The time of the last step down: congestion that follows it closely is the
    // same event going on, not a new one.
    std::uint64_t last_drop_=0;
    bool dropped_once_=false;
    // A raised level is on probation until this time: the first sign of send
    // backlog sends it back to probe_from_ before the PCM queue overflows.
    std::uint64_t probation_until_=0;
    std::size_t probe_from_=0;
    // After a step down, evidence of the same event is not counted again
    // before this time.
    std::uint64_t settle_until_=0;
    unsigned pressure_samples_=0;
    double max_pending_ms_=0,peak_queue_ms_=0;
    std::uint32_t sample(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,
                         double pending_ms,bool near_full);
    // The PCM queue depth of the last few samples, to tell a growing queue
    // from a deep one.
    std::array<double,3> recent_queue_{};
    std::size_t recent_count_=0,recent_next_=0;
    Reason reason_=Reason::none;
    bool adaptive_;
};
}
