#pragma once
#include "transport/windows.hpp"
#include <chrono>
namespace lhdc {
// Preserve the sample clock while spreading catch-up traffic over several
// intervals after a blocked submission. The previous packet sets the spacing.
constexpr auto media_deadline(std::chrono::steady_clock::time_point nominal,
                             std::chrono::steady_clock::time_point previous,
                             std::chrono::steady_clock::duration previous_duration) {
    const auto earliest=previous+previous_duration/2;
    return earliest>nominal ? earliest : nominal;
}
// Preroll, resume and a soft trim can leave a deep queue even with an
// on-time sender. Recover at most 5% per packet while the link has room.
// Never add catch-up debt when a late send already moved us behind schedule.
constexpr auto queue_pace_advance(std::chrono::steady_clock::duration packet_duration,
                                  std::chrono::steady_clock::duration lateness,
                                  double queue_ms,std::int64_t pending_us,bool window_blocked) {
    using namespace std::chrono;
    if (queue_ms<=40 || window_blocked || pending_us>=20000 || lateness>=milliseconds(1))
        return steady_clock::duration::zero();
    return packet_duration/20;
}
class Pacer {
public:
    Pacer();
    ~Pacer();
    Pacer(const Pacer&)=delete;
    Pacer& operator=(const Pacer&)=delete;
    void wait_until(std::chrono::steady_clock::time_point deadline);
private:
    HANDLE timer_;
};
}
