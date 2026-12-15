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
// counted again unless PCM was lost or the queue is about to overflow.
constexpr std::uint64_t settle_ms=800;
// Congestion this soon after a step down is the same event going on: the step
// did not relieve the link.
constexpr std::uint64_t chain_ms=2000;
// Confirm recovery before increasing packet rate. Once across that boundary,
// six quiet samples suffice for each step with the same packets per second.
constexpr std::uint64_t raise_stable_ms=600,costly_raise_stable_ms=1200,probation_ms=1000;
// Allow a deep queue to drain first, but keep a steady plateau eligible.
constexpr std::uint64_t deep_queue_stable_ms=3000;
// Back off only the steps we left. A transient at stream start must not
// consume most of a song even when a later probe also fails.
constexpr std::uint64_t base_retry_ms=1000,max_retry_ms=8000,hold_ms=8000;
constexpr std::uint64_t costly_retry_ms=2000,costly_max_retry_ms=12000;
// Congestion signals, sampled every 100 ms.
constexpr double pressure_pending_ms=40,window_pressure_ms=80,urgent_pending_ms=100;
constexpr double growth_ms=30,urgent_growth_ms=10;
constexpr double overflow_queue_ms=LHDC_USER_QUEUE_MS-30;
constexpr unsigned pressure_sample_count=3;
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
    for (std::size_t i=0;i<levels_.size();++i)
        retry_delay_.push_back(costlier(i)?costly_retry_ms:base_retry_ms);
    index_=levels_.size()-1;
}
std::size_t BitrateControl::cheaper_level(std::size_t index) const {
    for (std::size_t i=index;i-->0;)
        if (frames_per_packet_[i]>frames_per_packet_[index]) return i;
    return index;
}
void BitrateControl::leave(std::uint64_t now_ms,std::size_t target) {
    // A jump from 900 to 500 also crosses 600. Give that packet-rate
    // boundary its full cooldown even if we never encoded at 600.
    for (auto i=index_;i>target;--i) {
        retry_after_[i]=std::max(retry_after_[i],now_ms+retry_delay_[i]);
        if (i==index_ || costlier(i)) {
            const auto cap=costlier(i)?costly_max_retry_ms:max_retry_ms;
            retry_delay_[i]=std::min(cap,retry_delay_[i]*2);
        }
    }
}
void BitrateControl::reset_observations(std::uint64_t now_ms,std::uint64_t dropped_bytes) {
    last_sample_=stable_since_=entered_at_=now_ms;
    last_dropped_=dropped_bytes;
    recent_count_=recent_next_=0;
    max_pending_ms_=peak_queue_ms_=0;
    pressure_samples_=floor_hits_=0;
    probation_until_=settle_until_=0;
    dropped_once_=false;
}
void BitrateControl::moved(std::uint64_t now_ms,Reason reason) {
    probation_until_=0;
    // A rise that caused this step cannot count again as fresh growth.
    // Keep the current depth as the baseline for the next sample.
    recent_queue_[0]=recent_queue_[(recent_next_+recent_queue_.size()-1)%recent_queue_.size()];
    recent_count_=recent_next_=1;
    pressure_samples_=0;
    stable_since_=now_ms;
    entered_at_=now_ms;
    settle_until_=now_ms+settle_ms;
    reason_=reason;
}
std::uint32_t BitrateControl::observe(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,double pending_ms) {
    return sample(now_ms,queue_ms,dropped_bytes,pending_ms,false);
}
std::uint32_t BitrateControl::before_packet(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,
                                             double pending_ms,bool near_full) {
    return sample(now_ms,queue_ms,dropped_bytes,pending_ms,near_full);
}
std::uint32_t BitrateControl::sample(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,
                                     double pending_ms,bool near_full) {
    if (!adaptive_) return bitrate();
    max_pending_ms_=std::max(max_pending_ms_,pending_ms);
    peak_queue_ms_=std::max(peak_queue_ms_,queue_ms);
    const bool dropped=dropped_bytes>last_dropped_;
    double lowest=queue_ms;
    for (std::size_t i=0;i<recent_count_;++i) lowest=std::min(lowest,recent_queue_[i]);
    // The reader may have trimmed the queue since the peak. Only combine
    // a transient peak with independent evidence of transport pressure.
    const bool rising=peak_queue_ms_-lowest>=growth_ms;
    const bool early=near_full && pending_ms>=window_pressure_ms && (dropped || rising);
    const bool severe=early || (max_pending_ms_>=urgent_pending_ms && (dropped || rising));
    const bool emergency=severe && mtu_known_ && cheaper_level(index_)<index_;
    if (!emergency && now_ms-last_sample_<sample_interval_ms) return bitrate();
    last_sample_=now_ms;
    pending_ms=max_pending_ms_;
    max_pending_ms_=peak_queue_ms_=0;
    // A level that held this long starts over with the shortest delay, and so
    // does every level below it: carrying it means the link carries them.
    if (now_ms-entered_at_>=hold_ms)
        for (std::size_t i=0;i<=index_;++i) retry_delay_[i]=costlier(i)?costly_retry_ms:base_retry_ms;
    // How far the queue rose over the last few samples. A queue that is deep
    // but steady has not risen.
    const auto growth=queue_ms-lowest;
    recent_queue_[recent_next_]=queue_ms;
    recent_next_=(recent_next_+1)%recent_queue_.size();
    recent_count_=std::min(recent_count_+1,recent_queue_.size());
    last_dropped_=dropped_bytes;
    const bool backlog=pending_ms>=pressure_pending_ms;
    const bool growing=growth>=growth_ms;
    // A steady queue after a resume can be near the limit for minutes.
    // An absolute threshold alone would repeatedly penalize a clean link.
    const bool overflow=queue_ms>=overflow_queue_ms && (backlog || growth>=urgent_growth_ms);
    pressure_samples_=backlog||growing ? pressure_samples_+1 : 0;
    const bool urgent=dropped || overflow || (pending_ms>=urgent_pending_ms && growth>=urgent_growth_ms);
    // A full transmit window plus rising PCM means a smaller one-frame
    // packet may arrive too late to prevent an overflow. Skip equal-cost
    // rates, including during settling. A delayed completion alone is common.
    if (emergency) {
        const auto cheaper=cheaper_level(index_);
        if (cheaper<index_) {
            leave(now_ms,cheaper);
            index_=cheaper;
            moved(now_ms,dropped?Reason::loss:overflow?Reason::overflow:Reason::backlog);
            last_drop_=now_ms;
            dropped_once_=true;
            return bitrate();
        }
    }
    // Even a successful transition to one frame per packet can see a single
    // slow completion. Require confirmation unless the queue or window is at risk.
    const bool probing=now_ms<probation_until_;
    const bool sustained=pressure_samples_>=2;
    const bool window_pressure=pending_ms>=window_pressure_ms || (near_full && backlog);
    const bool probe_pressure=growing || window_pressure || sustained;
    const bool congested=urgent || (probing && probe_pressure) || pressure_samples_>=pressure_sample_count;
    const auto cause=dropped?Reason::loss:overflow?Reason::overflow:backlog?Reason::backlog:Reason::queue_growth;
    if (congested && probing) {
        // A probe that failed returns to the level it came from.
        leave(now_ms,probe_from_);
        index_=probe_from_;
        moved(now_ms,Reason::probe_failed);
        last_drop_=now_ms; dropped_once_=true;
    } else if (congested && now_ms<settle_until_ && !overflow && !dropped) {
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
                leave(now_ms,index_-1);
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
            const auto target=chained&&mtu_known_?cheaper:index_-1;
            leave(now_ms,target);
            index_=target;
            last_drop_=now_ms; dropped_once_=true;
            moved(now_ms,cause);
        }
    } else if (growing || window_pressure || sustained || near_full) {
        stable_since_=now_ms;
    } else if (!backlog && index_+1<levels_.size() && now_ms>=retry_after_[index_+1]) {
        // One mildly late sample skips a probe without erasing prior stable time.
        const auto stable_ms=queue_ms>=overflow_queue_ms ? deep_queue_stable_ms :
            costlier(index_+1) ? costly_raise_stable_ms : raise_stable_ms;
        if (now_ms-stable_since_<stable_ms) return bitrate();
        probe_from_=index_;
        ++index_;
        stable_since_=now_ms;
        entered_at_=now_ms;
        probation_until_=now_ms+probation_ms;
        floor_hits_=0;
        pressure_samples_=0;
        reason_=Reason::raise;
    }
    return bitrate();
}
}
