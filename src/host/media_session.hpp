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
// Count audio time across bitrate changes, including mixed one- and two-frame packets.
constexpr bool media_window_full(std::size_t packets,std::uint64_t samples,std::uint32_t sample_rate) {
    return packets>=LHDC_MEDIA_SEND_WINDOW_MAX ||
        (packets>=LHDC_MEDIA_SEND_WINDOW && samples*1000>=std::uint64_t(sample_rate)*LHDC_MEDIA_SEND_DEPTH_MS);
}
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
    SendTiming send(std::span<const std::uint8_t> sdu,std::uint32_t samples);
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
    SendTiming retire_media();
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
    struct PendingPacket {
        std::unique_ptr<Transport::PendingSend> request;
        std::uint32_t samples;
    };
    std::deque<PendingPacket> pending_media_;
    std::uint64_t pending_samples_=0;
    bool finished_=false;
    std::mutex request_mutex_;
    std::condition_variable request_done_;
    Request request_=Request::none;
    bool request_result_=false;
    std::atomic<bool> media_suspended_=false,peer_suspended_=false;
};
}
