#pragma once
#include "profile.hpp"
#include <cstdint>
#include <vector>
namespace lhdc {
// The caller applies changes only after the encoder has emitted a whole packet.
//
// The controller keeps the stream at the rate the user chose and gives up as
// little of it as it can:
// - One congestion event costs one step. After a step down the backlog of the
//   faster rate still has to drain, so the same evidence is not counted again
//   while it settles; only a queue about to overflow steps again at once.
// - A rate that held for a long time in this session is proven. The link
//   carried it, so a failure of it is treated as a disturbance: it is retried
//   within seconds, and the ladder returns to it in one move instead of one
//   step every few seconds. Every raise is on probation and goes back at the
//   first sign of send backlog.
// - Rates that were never proven keep the cautious climb and backoff.
class BitrateControl {
public:
    // payload_mtu is the media payload the encoder may fill per packet. When it
    // is known, the ladder knows how many frames each level packs into one
    // packet, so it can tell which steps actually lower the packet rate.
    BitrateControl(Profile ceiling,bool adaptive,std::uint64_t now_ms=0,std::uint32_t payload_mtu=0);
    std::uint32_t bitrate() const { return levels_[index_]; }
    std::uint32_t observe(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,double pending_ms);
private:
    // True when moving from level-1 up to level packs fewer frames per packet,
    // i.e. the step raises the packet rate on the air.
    bool costlier(std::size_t level) const { return level>0 && frames_per_packet_[level]<frames_per_packet_[level-1]; }
    // A level at or below the highest rate that held long enough in this
    // session. Carrying a higher rate means the link carries a lower one.
    bool proven(std::size_t level) const { return proven_top_>=0 && level<=static_cast<std::size_t>(proven_top_); }
    // The retry delay a level starts from: short for a proven level, long for
    // an unproven level that raises the packet rate.
    std::uint64_t base_retry(std::size_t level) const;
    // The highest level below index that sends fewer packets per second, or
    // the next level down when every lower level sends as many.
    std::size_t cheaper_level(std::size_t index) const;
    // The level a raise from the current one goes to: the next level, or the
    // highest proven level reachable without passing a blocked one.
    std::size_t raise_target(std::uint64_t now_ms) const;
    void fail_level(std::uint64_t now_ms);
    void moved(std::uint64_t now_ms);
    std::vector<std::uint32_t> levels_;
    std::vector<unsigned> frames_per_packet_;
    std::vector<std::uint64_t> retry_after_,retry_delay_;
    std::size_t index_=0;
    // Index of the lowest level a single stall may reach. Persistent failure at
    // that level opens the levels below it, down to the protocol floor.
    std::size_t soft_floor_=0;
    // Highest level that held for the proving time, or -1.
    long proven_top_=-1;
    unsigned floor_hits_=0;
    std::uint64_t last_floor_hit_=0;
    std::uint64_t last_sample_,stable_since_,entered_at_,last_dropped_=0;
    // A raised level is on probation until this time: the first sign of send
    // backlog sends it back to probe_from_ before the PCM queue overflows.
    std::uint64_t probation_until_=0;
    std::size_t probe_from_=0;
    // After a step down, evidence of the same event is not counted again
    // before this time.
    std::uint64_t settle_until_=0;
    unsigned pressure_samples_=0;
    double max_pending_ms_=0;
    bool adaptive_;
};
}
