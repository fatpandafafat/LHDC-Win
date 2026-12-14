#pragma once
#include "signalling.hpp"
#include "avdtp/stream.hpp"
#include <optional>
#include <atomic>
#include <thread>
#include <memory>
#include <deque>
#include <mutex>
#include <condition_variable>
#include "audio/volume_sync.hpp"
namespace lhdc {
void inspect_playback_compatibility(Profile profile);
struct SessionCompletion { std::uint64_t bytes; ULONG pending_signal,pending_media,pending_avrcp; };
class MediaSession {
public:
    bool supports_bitrate(Profile profile) const;
    MediaSession(std::uint64_t remote,Profile profile,bool control_volume=true);
    ~MediaSession();
    MediaSession(const MediaSession&)=delete;
    void discover();
    void poll_idle();
    bool configured_for(Profile profile) const;
    void configure(Profile profile);
    void open_media();
    void close_prepared();
    const avdtp::Bytes& peer_capabilities() const { return peer_caps_; }
    avdtp::ConfigurationReadback configuration_readback() const { return stream_.value().configuration_readback(); }
    void start(std::uint32_t block_samples);
    void check();
    SendTiming send(std::span<const std::uint8_t> sdu);
    // Suspends the running stream so the headphones are free to serve another
    // source; the media channel stays open. Queued packets are sent first.
    void suspend_media();
    // Starts a suspended stream again. False when the headphones refused,
    // for example while they play from another device.
    bool resume_media();
    // The stream is suspended, by suspend_media() or by the headphones.
    bool media_suspended() const { return media_suspended_.load(); }
    // The headphones suspended the stream themselves, normally because
    // another device started playing to them. Cleared by a resume.
    bool peer_suspended() const { return peer_suspended_.load(); }
    SessionCompletion finish();
    const LHDC_INFO& media_info() const { return media_info_; }
    // Live state of the media channel, including the driver's in-flight
    // transfer limit, the negotiated link mode and the observed Bluetooth
    // transfer latency.
    LHDC_INFO channel_info();
private:
    void stop_monitor();
    enum class Request { none,suspend,start };
    // The monitor owns the signalling reads while the stream runs, so the
    // stream exchanges that follow Start run on it.
    bool request(Request request);
    void serve_request();
    void drain_media();
    Transport transport_;
    std::unique_ptr<VolumeSync> volume_;
    Signalling protocol_;
    Profile profile_;
    avdtp::Bytes peer_caps_;
    std::uint8_t remote_seid_=0;
    std::optional<avdtp::Stream> stream_;
    LHDC_INFO media_info_{};
    std::thread monitor_;
    std::atomic<bool> stop_=false,signal_failed_=false;
    std::exception_ptr monitor_error_;
    std::uint64_t sent_bytes_=0;
    std::deque<std::unique_ptr<Transport::PendingSend>> pending_media_;
    std::deque<std::uint32_t> pending_sizes_;
    std::uint64_t pending_bytes_=0;
    bool finished_=false;
    std::mutex request_mutex_;
    std::condition_variable request_done_;
    Request request_=Request::none;
    bool request_result_=false;
    std::atomic<bool> media_suspended_=false,peer_suspended_=false;
};
}
