#pragma once
#include <cstdint>
namespace lhdc {
// Count episodes separately from individual blocking calls. A sequence of
// late packets can exhaust the reader even if no one send takes 100 ms.
struct MediaPressure {
    std::uint64_t episodes=0,blocked=0,late=0;
    unsigned consecutive=0;
    bool active=false;
    void reset() { active=false;consecutive=0; }
    bool update(std::int64_t gap_us,std::int64_t expected_us,std::int64_t age_us,
                bool blocked_window,bool loss) {
        if (blocked_window) ++blocked;
        const bool delayed=expected_us>0 && gap_us>=2*expected_us;
        if (delayed) { ++late;++consecutive; }
        else consecutive=0;
        if (!loss && age_us<40000 && !blocked_window && !delayed) active=false;
        if (active || !(loss || consecutive>=3 || (age_us>=100000 && (blocked_window || delayed)))) return false;
        active=true;++episodes;
        return true;
    }
};
}
