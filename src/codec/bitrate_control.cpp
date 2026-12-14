#include "bitrate_control.hpp"
#include <algorithm>
namespace lhdc {
namespace {
// The ladder never goes below the rate the protocol guarantees, and it starts
// at the rate the user asked for.
constexpr std::uint32_t floor_kbps=400;
constexpr std::uint64_t sample_interval_ms=100;
// A step down lowers only the frames encoded after it. The packets of the
// faster rate that are already queued keep the backlog up for a while, and
// counting that backlog again walked one stall down three or four steps in
// as many tenths of a second. Within this window the same event is not
// counted again; only a PCM queue about to overflow steps down at once.
constexpr std::uint64_t settle_ms=800;
// Congestion this soon after a step down is the same event going on: the step
// did not relieve the link.
constexpr std::uint64_t chain_ms=2000;
// A raise waits for this long a clean run. A raise that doubles the packet
// rate on the air waits longer. A raised level is on probation for
// probation_ms.
constexpr std::uint64_t raise_stable_ms=2000,costly_raise_stable_ms=5000,probation_ms=2000;
// A level that is left is not tried again before its delay. The delay doubles
// with every departure, so a level the link cannot carry is left alone, and it
// starts over once the level held for hold_ms.
constexpr std::uint64_t base_retry_ms=2000,max_retry_ms=60000,hold_ms=30000;
// Congestion signals, sampled every 100 ms.
constexpr double pressure_pending_ms=40,urgent_pending_ms=100;
constexpr double growth_ms=30,urgent_growth_ms=10;
// The PCM queue holds 200 ms; the reader trims it at the limit.
constexpr double overflow_queue_ms=170;
constexpr unsigned pressure_sample_count=3;
// A deep queue on a clean link is drained to the depth recovery retains. Each
// drain skips audio once, so drains are kept apart.
constexpr double drain_queue_ms=60;
constexpr std::uint64_t drain_stable_ms=2000,drain_interval_ms=15000;
// Failures at a level that has no cheaper level below it that are further
// apart than this are unrelated.
constexpr std::uint64_t floor_window_ms=10000;
constexpr unsigned floor_hit_limit=3;
}
const char* BitrateControl::name(Reason reason) {
    switch(reason) {
    case Reason::backlog: return "backlog";
    case Reason::queue_growth: return "queue_growth";
    case Reason::overflow: return "overflow";
    case Reason::loss: return "loss";
    case Reason::probe_failed: return "probe_failed";
    case Reason::raise: return "raise";
    default: return "none";
    }
}
BitrateControl::BitrateControl(Profile ceiling,bool adaptive,std::uint64_t now_ms,std::uint32_t payload_mtu)
    :last_sample_(now_ms),stable_since_(now_ms),entered_at_(now_ms),adaptive_(adaptive) {
    validate_profile(ceiling);
    // The ladder holds every rate the encoder can produce between the protocol
    // floor and the chosen rate, so the steps between two rates exist.
    for (const auto kbps:selectable_bitrates(ceiling.sample_rate))
        if (kbps>=floor_kbps && kbps<=ceiling.kbps) levels_.push_back(kbps);
    // A ceiling that the encoder table cannot express is still the top step.
    if (levels_.empty()||levels_.back()!=ceiling.kbps) levels_.push_back(ceiling.kbps);
    // The encoder packs whole frames up to the payload MTU. Without a known
    // MTU every level counts as one frame per packet, so no step is costlier.
    mtu_known_=payload_mtu!=0;
    for (const auto kbps:levels_) {
        const auto frame=encoded_frame_bytes({ceiling.sample_rate,ceiling.bits,kbps});
        frames_per_packet_.push_back(payload_mtu>=frame?payload_mtu/frame:1u);
    }
    retry_after_.resize(levels_.size());
    retry_delay_.assign(levels_.size(),base_retry_ms);
    index_=levels_.size()-1;
}
std::size_t BitrateControl::cheaper_level(std::size_t index) const {
    for (std::size_t i=index;i-->0;)
        if (frames_per_packet_[i]>frames_per_packet_[index]) return i;
    return index;
}
void BitrateControl::leave(std::uint64_t now_ms) {
    // Only the level the ladder leaves is backed off, once per departure.
    retry_after_[index_]=now_ms+retry_delay_[index_];
    retry_delay_[index_]=std::min(max_retry_ms,retry_delay_[index_]*2);
}
void BitrateControl::moved(std::uint64_t now_ms,Reason reason) {
    probation_until_=0;
    pressure_samples_=0;
    stable_since_=now_ms;
    entered_at_=now_ms;
    settle_until_=now_ms+settle_ms;
    reason_=reason;
}
std::uint32_t BitrateControl::observe(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,double pending_ms) {
    if (!adaptive_) return bitrate();
    max_pending_ms_=std::max(max_pending_ms_,pending_ms);
    if (now_ms-last_sample_<sample_interval_ms) return bitrate();
    last_sample_=now_ms;
    pending_ms=max_pending_ms_;
    max_pending_ms_=0;
    // A level that held this long starts over with the shortest delay, and so
    // does every level below it: carrying it means the link carries them.
    if (now_ms-entered_at_>=hold_ms)
        for (std::size_t i=0;i<=index_;++i) retry_delay_[i]=base_retry_ms;
    // How far the queue rose over the last few samples. A queue that is deep
    // but steady has not risen.
    double lowest=queue_ms;
    for (std::size_t i=0;i<recent_count_;++i) lowest=std::min(lowest,recent_queue_[i]);
    const auto growth=queue_ms-lowest;
    recent_queue_[recent_next_]=queue_ms;
    recent_next_=(recent_next_+1)%recent_queue_.size();
    recent_count_=std::min(recent_count_+1,recent_queue_.size());
    const bool dropped=dropped_bytes>last_dropped_;
    last_dropped_=dropped_bytes;
    const bool backlog=pending_ms>=pressure_pending_ms;
    const bool growing=growth>=growth_ms;
    const bool overflow=queue_ms>=overflow_queue_ms;
    pressure_samples_=backlog||growing ? pressure_samples_+1 : 0;
    const bool urgent=dropped || overflow || (pending_ms>=urgent_pending_ms && growth>=urgent_growth_ms);
    // A level that was just raised has not proven anything yet. Send backlog
    // during its first seconds means the link cannot carry it; going back at
    // once costs nothing, waiting for the queue to fill costs a gap.
    const bool probing=now_ms<probation_until_;
    const bool congested=urgent || (probing && (backlog||growing)) || pressure_samples_>=pressure_sample_count;
    const auto cause=dropped?Reason::loss:overflow?Reason::overflow:backlog?Reason::backlog:Reason::queue_growth;
    if (congested && probing) {
        // A probe that failed returns to the level it came from.
        leave(now_ms);
        index_=probe_from_;
        moved(now_ms,Reason::probe_failed);
        last_drop_=now_ms; dropped_once_=true;
    } else if (congested && now_ms<settle_until_ && !overflow) {
        // The backlog of the last step is still draining. It is the same
        // event, so it costs nothing more, but the level is not clean either.
        pressure_samples_=0;
        stable_since_=now_ms;
    } else if (congested) {
        const auto cheaper=cheaper_level(index_);
        if (index_==0) {
            // Nothing below the protocol floor.
            stable_since_=now_ms;
            pressure_samples_=0;
            return bitrate();
        }
        if (mtu_known_ && cheaper==index_) {
            // Every level below sends as many packets as this one, so a step
            // down relieves the radio little. Only close repeated failures
            // take it.
            floor_hits_=now_ms-last_floor_hit_<=floor_window_ms?floor_hits_+1:1;
            last_floor_hit_=now_ms;
            if (floor_hits_>=floor_hit_limit) {
                leave(now_ms);
                --index_;
                floor_hits_=0;
                last_drop_=now_ms; dropped_once_=true;
                moved(now_ms,cause);
            } else {
                // The level stays, so it keeps its time held; the hit only
                // waits out the settling window like a step would.
                pressure_samples_=0;
                stable_since_=now_ms;
                settle_until_=now_ms+settle_ms;
            }
        } else {
            // One congestion event costs one step. Congestion that goes on
            // after the step settled means the step did not relieve the
            // link: go to the highest level that sends fewer packets.
            const bool chained=dropped_once_ && now_ms-last_drop_<=chain_ms;
            leave(now_ms);
            index_=chained&&mtu_known_?cheaper:index_-1;
            last_drop_=now_ms; dropped_once_=true;
            moved(now_ms,cause);
        }
    } else if (backlog || growing) {
        stable_since_=now_ms;
    } else if (!probing && queue_ms>drain_queue_ms && now_ms-stable_since_>=drain_stable_ms && now_ms>=next_drain_) {
        // The link is clean, but the queue a stall left behind does not drain
        // on its own. Trim it once; raising waits for the next sample.
        drain_=true;
        next_drain_=now_ms+drain_interval_ms;
    } else if (index_+1<levels_.size() && now_ms>=retry_after_[index_+1] &&
        now_ms-stable_since_>=(costlier(index_+1)?costly_raise_stable_ms:raise_stable_ms)) {
        probe_from_=index_;
        ++index_;
        stable_since_=now_ms;
        entered_at_=now_ms;
        probation_until_=now_ms+probation_ms;
        pressure_samples_=0;
        reason_=Reason::raise;
    }
    return bitrate();
}
}
