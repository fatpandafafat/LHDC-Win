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
