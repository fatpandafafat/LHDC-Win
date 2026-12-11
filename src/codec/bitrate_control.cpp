#include "bitrate_control.hpp"
#include <algorithm>
namespace lhdc {
namespace {
// The ladder never goes below the rate the protocol guarantees, and it starts
// at the rate the user asked for.
constexpr std::uint32_t floor_kbps=400;
// A stall may cost the user at most this share of the rate they chose: a
// ceiling of 1000 kbps keeps 700, a ceiling of 800 keeps 600. Without it the
// ladder fell from any ceiling to the protocol floor, which turned a short
// stall into a collapse to the worst tier the encoder can produce.
constexpr std::uint32_t keep_percent=70;
constexpr std::uint64_t sample_interval_ms=100,stable_interval_ms=3000,recovery_interval_ms=3000;
// A level that just failed is not probed again before this delay. It doubles
// with every failure, so a level that cannot be carried is left alone, and it
// starts over once the level holds.
constexpr std::uint64_t initial_retry_ms=6000,max_retry_ms=60000;
// A level that packs fewer frames per packet than the one below it doubles
// the packets the radio has to carry (at a 665 byte payload, 500 kbps sends
// two frames per packet and 600 kbps only one). On a link that carries the
// lower packet rate but not the higher one, every probe of that level ends in
// a stall, so it is probed only after a long clean run, backs off for minutes,
// and counts as working only after it has held for a minute.
constexpr std::uint64_t costly_stable_ms=15000,costly_initial_retry_ms=30000,costly_max_retry_ms=600000,costly_hold_ms=60000;
constexpr double stable_queue_ms=80,pressure_queue_ms=90,urgent_queue_ms=110;
constexpr double pressure_pending_ms=40,urgent_pending_ms=100;
constexpr unsigned pressure_sample_count=3;
// Failures at the soft floor that are further apart than this are unrelated.
constexpr std::uint64_t floor_window_ms=10000;
constexpr unsigned floor_hit_limit=3;
}
BitrateControl::BitrateControl(Profile ceiling,bool adaptive,std::uint64_t now_ms,std::uint32_t payload_mtu)
    :last_sample_(now_ms),stable_since_(now_ms),entered_at_(now_ms),next_raise_(now_ms+stable_interval_ms),adaptive_(adaptive) {
    validate_profile(ceiling);
    // The floor is the higher of the protocol's rate and the share of the
    // chosen rate a stall may cost.
    const auto keep=(ceiling.kbps*keep_percent+99)/100;
    const auto soft=std::max(floor_kbps,keep);
    // The ladder holds every rate the encoder can produce, so the steps
    // between two rates exist. The levels between the protocol floor and the
    // soft floor are kept as well, but a single stall never reaches them:
    // only repeated failure at the soft floor opens them.
    for (const auto kbps:selectable_bitrates(ceiling.sample_rate))
        if (kbps>=floor_kbps && kbps<=ceiling.kbps) levels_.push_back(kbps);
    // A ceiling that the encoder table cannot express is still the top step.
    if (levels_.empty()||levels_.back()!=ceiling.kbps) levels_.push_back(ceiling.kbps);
    for (std::size_t i=0;i<levels_.size();++i)
        if (levels_[i]>=soft) { soft_floor_=i; break; }
    // The encoder packs whole frames up to the payload MTU. Without a known
    // MTU every level counts as one frame per packet, so no step is costlier.
    for (const auto kbps:levels_) {
        const auto frame=encoded_frame_bytes({ceiling.sample_rate,ceiling.bits,kbps});
        frames_per_packet_.push_back(payload_mtu>=frame?payload_mtu/frame:1u);
    }
    retry_after_.resize(levels_.size());
    for (std::size_t i=0;i<levels_.size();++i)
        retry_delay_.push_back(costlier(i)?costly_initial_retry_ms:initial_retry_ms);
    // The rate the user chose is the level the stream runs at. The ladder only
    // moves down from there when the link cannot carry it, and back up when it
    // can. A rate that was chosen while the stream was running starts there
    // as well, instead of at the conservative level.
    index_=levels_.size()-1;
}
std::size_t BitrateControl::cheaper_level(std::size_t index) const {
    for (std::size_t i=index;i-->0;)
        if (frames_per_packet_[i]>frames_per_packet_[index]) return i;
    return index-1;
}
void BitrateControl::fail_level(std::uint64_t now_ms) {
    // A failed rate should not be probed every few seconds. Keep lower
    // supported rates available while backing off that level. Only the level
    // the ladder leaves is backed off, once per departure: failures while the
    // soft floor holds do not stack minutes of delay onto it.
    const auto cap=costlier(index_)?costly_max_retry_ms:max_retry_ms;
    retry_after_[index_]=now_ms+retry_delay_[index_];
    retry_delay_[index_]=std::min(cap,retry_delay_[index_]*2);
}
std::uint32_t BitrateControl::observe(std::uint64_t now_ms,double queue_ms,std::uint64_t dropped_bytes,double pending_ms) {
    if (!adaptive_) return bitrate();
    max_pending_ms_=std::max(max_pending_ms_,pending_ms);
    if (now_ms-last_sample_<sample_interval_ms) return bitrate();
    last_sample_=now_ms;
    pending_ms=max_pending_ms_;
    max_pending_ms_=0;
    const bool dropped=dropped_bytes>last_dropped_;
    last_dropped_=dropped_bytes;
    // Recovery retains 30ms of PCM. React before the bounded queues overflow.
    const bool sending_backlog=pending_ms>=pressure_pending_ms && queue_ms>stable_queue_ms;
    pressure_samples_=queue_ms>=pressure_queue_ms || sending_backlog ? pressure_samples_+1 : 0;
    const bool urgent=dropped || queue_ms>=urgent_queue_ms || (pending_ms>=urgent_pending_ms && queue_ms>stable_queue_ms);
    // A level that was just raised has not proven anything yet. Send backlog
    // during its first seconds means the link cannot carry it; going back at
    // once costs nothing, waiting for the queue to fill costs a gap.
    const bool probing=index_>0 && now_ms<probation_until_;
    if (urgent || (probing && pending_ms>=pressure_pending_ms) || pressure_samples_>=pressure_sample_count) {
        if (probing) {
            // A probe that failed returns to the level it came from, even
            // when that is below the soft floor: the level below just held.
            fail_level(now_ms);
            --index_;
        } else if (index_>soft_floor_) {
            // The ladder has a step between every two rates now, and the floor
            // keeps the share of the chosen rate a stall may cost, so the stream
            // gives up one step at a time. A single event never costs two steps:
            // the congestion that follows is judged on its own evidence.
            fail_level(now_ms);
            --index_;
        } else if (index_>0) {
            // The soft floor failed again. Count the failures that follow one
            // another closely; the third one opens the levels below it. Levels
            // that send as many packets as this one do not relieve the radio,
            // so go straight to the highest level that sends fewer.
            floor_hits_=now_ms-last_floor_hit_<=floor_window_ms?floor_hits_+1:1;
            last_floor_hit_=now_ms;
            if (floor_hits_>=floor_hit_limit) {
                const auto target=cheaper_level(index_);
                fail_level(now_ms);
                // Every level skipped on the way is backed off as well, so the
                // ladder does not walk back up through them one probe at a time.
                for (auto i=index_;i-->target+1;) {
                    retry_after_[i]=std::max(retry_after_[i],now_ms+retry_delay_[i]);
                }
                index_=target; floor_hits_=0;
            }
        }
        probation_until_=0;
        pressure_samples_=0;
        stable_since_=now_ms;
        entered_at_=now_ms;
        next_raise_=now_ms+recovery_interval_ms;
    } else if (queue_ms>stable_queue_ms || pending_ms>=pressure_pending_ms) {
        stable_since_=now_ms;
    } else if (index_+1<levels_.size() && now_ms>=next_raise_ && now_ms>=retry_after_[index_+1] &&
        now_ms-stable_since_>=(costlier(index_+1)?costly_stable_ms:stable_interval_ms)) {
        ++index_;
        stable_since_=now_ms;
        entered_at_=now_ms;
        next_raise_=now_ms+stable_interval_ms;
        probation_until_=now_ms+stable_interval_ms;
    }
    // A level that held long enough counts as working, so a later failure of
    // it starts over with the shortest delay.
    if (now_ms-entered_at_>=(costlier(index_)?costly_hold_ms:stable_interval_ms))
        retry_delay_[index_]=costlier(index_)?costly_initial_retry_ms:initial_retry_ms;
    return bitrate();
}
}
