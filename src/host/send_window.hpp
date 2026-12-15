#pragma once
#include "transport/windows.hpp"
#include <algorithm>
#include <array>
#include <memory>
namespace lhdc {
// Count audio time across bitrate changes, including mixed one- and two-frame packets.
constexpr bool media_window_full(std::size_t packets,std::uint64_t samples,std::uint32_t sample_rate) {
    return packets>=LHDC_MEDIA_SEND_WINDOW_MAX ||
        (packets>=LHDC_MEDIA_SEND_WINDOW && samples*1000>=std::uint64_t(sample_rate)*LHDC_MEDIA_SEND_DEPTH_MS);
}
struct SendPressure { std::int64_t age_us; bool near_full; };
// Requests have stable addresses throughout the session, including cancellation.
template<class Request>
class SendWindow {
    static constexpr DWORD media_send_timeout_ms=500;
    struct Slot {
        std::unique_ptr<Request> request;
        std::uint32_t samples=0;
    };
    std::array<Slot,LHDC_MEDIA_SEND_WINDOW_MAX> slots_{};
    std::size_t head_=0,count_=0;
    std::uint64_t pending_samples_=0;
    SendTiming retire() {
        auto& packet=slots_[head_];
        const auto timing=packet.request->wait(media_send_timeout_ms);
        pending_samples_-=packet.samples;
        head_=(head_+1)%slots_.size();
        --count_;
        return timing;
    }
public:
    template<class Factory>
    void prepare(Factory factory) {
        if (count_) throw std::logic_error("Send window is active");
        for (auto& slot:slots_) slot.request=factory();
    }
    void drain() { while (count_) retire(); }
    void clear() {
        for (auto& slot:slots_) slot.request.reset();
        head_=count_=pending_samples_=0;
    }
    SendPressure pressure(std::uint32_t rate) const {
        // A completed prefix is retired by send(). Ignore it for preflight.
        auto samples=pending_samples_;
        for (std::size_t i=0;i<count_;++i) {
            const auto& packet=slots_[(head_+i)%slots_.size()];
            const auto age=packet.request->pending_age_us();
            if (age) return {age, count_-i>=LHDC_MEDIA_SEND_WINDOW_MAX-1 ||
                samples*1000>=std::uint64_t(rate)*LHDC_MEDIA_SEND_DEPTH_MS*4/5};
            samples-=packet.samples;
        }
        return {};
    }
    template<class Submit>
    SendTiming send(std::uint32_t rate,std::uint32_t samples,Submit submit) {
        SendTiming timing;
        // Retire in RTP order. The negotiated ceiling can be twice the current
        // bitrate, so a byte budget would grow just when the link is struggling.
        // Retire the completed prefix promptly. The first unfinished request
        // is the oldest, even if later transfers completed out of order.
        while (count_) {
            const auto& head=*slots_[head_].request;
            if (!head.completed()) {
                if (!media_window_full(count_,pending_samples_,rate)) break;
                timing.window_blocked=true;
            }
            const auto retired=retire();
            timing.wait_us+=retired.wait_us;
            timing.completion_us+=retired.completion_us;
            timing.pending_age_us=std::max(timing.pending_age_us,retired.pending_age_us);
            timing.pending=timing.pending || retired.pending;
        }
        auto& packet=slots_[(head_+count_)%slots_.size()];
        submit(*packet.request);
        timing.submit_us=packet.request->timing().submit_us;
        timing.pending=timing.pending || packet.request->timing().pending;
        packet.samples=samples;
        ++count_;
        pending_samples_+=samples;
        timing.pending_age_us=std::max(timing.pending_age_us,slots_[head_].request->pending_age_us());
        return timing;
    }
};
}
