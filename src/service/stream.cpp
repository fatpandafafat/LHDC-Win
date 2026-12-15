#include "stream.hpp"
#include "progress_log.hpp"
#include "media_pressure.hpp"
#include "status.hpp"
#include "codec/bitrate_control.hpp"
#include <sstream>
#include <syncstream>
#include "audio/direct_pcm.hpp"
#include "audio/hfp_activity.hpp"
#include "audio/pcm_reader.hpp"
#include "audio/spatial_audio.hpp"
#include "audio/windows_audio.hpp"
#include "host/media_session.hpp"
#include "host/pacer.hpp"
#include "host/json.hpp"
#include "media/packetizer.hpp"
#include "transport/windows.hpp"
#include "control/rfcomm.hpp"
#include <chrono>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <future>
#include <memory>
#include <stop_token>
#include <shlobj.h>
#include <userenv.h>
#include <wtsapi32.h>
namespace lhdc {
Profile service_profile() {

    Profile profile{}; DWORD size=sizeof(profile);
    static_assert(sizeof(Profile)==12);
    const auto result=RegGetValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\LHDC-Win",L"Profile",RRF_RT_REG_BINARY,nullptr,&profile,&size);
    if (result!=ERROR_SUCCESS || size!=sizeof(profile)) throw std::runtime_error("Service codec profile is missing or invalid, Win32="+std::to_string(result));
    validate_profile(profile);
    return profile;
}
namespace {
bool same(Profile a,Profile b) { return a.sample_rate==b.sample_rate && a.bits==b.bits && a.kbps==b.kbps; }
// The delay the Bluetooth path adds before the earbud plays the audio. The
// audio engine cannot be told about it: it rejects a hardware latency that
// does not fit the render buffer it allocated, and 40 ms already makes every
// client fail to open the endpoint. The number is therefore measured and
// logged, not declared. Without a live measurement the configured bitrate
// sets the estimate: the widest stream sits deepest in the pipeline.
unsigned pipeline_latency_ms(unsigned kbps,double queue_ms,std::int64_t pending_age_us) {
    constexpr unsigned encode_interval_ms=20;
    if (queue_ms>0 || pending_age_us>0) {
        const auto measured=static_cast<unsigned>(queue_ms+pending_age_us/1000.0+encode_interval_ms+0.5);
        return measured?measured:1u;
    }
    return kbps>=1000?200u:50u;
}
std::uint64_t clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool stopped(HANDLE stop) {
    const auto result=WaitForSingleObject(stop,0);
    if (result!=WAIT_OBJECT_0 && result!=WAIT_TIMEOUT) throw std::runtime_error("Service stop wait failed");
    return result==WAIT_OBJECT_0;
}
// The spatial audio policy keeps the endpoint free of a renderer. Dolby
// Access registers its renderer when the endpoint appears, so the policy is
// applied again while the stream runs.
void apply_spatial_policy() {
    try { apply_spatial_audio_policy(spatial_audio_enabled()); }
    catch (const std::exception& error) {
        std::osyncstream(std::cerr)<<"{\"event\":\"spatial_audio_error\",\"message\":"<<json_string(error.what())<<"}"<<std::endl;
    }
}
// The media session broker belongs to the user session. A process that runs
// with the system token cannot reach it, so the request is handed to the
// host binary running as the user who owns the session.
bool run_as_user(const wchar_t* argument) {
    const auto session=WTSGetActiveConsoleSessionId();
    std::osyncstream(std::cout)<<"{\"event\":\"media_user_request\",\"argument\":"<<json_string(audio_utf8(argument))
        <<",\"session\":"<<static_cast<long long>(session)<<"}"<<std::endl;
    if(session==0xFFFFFFFF||session==0) return false;
    HANDLE raw=nullptr;
    if(!WTSQueryUserToken(session,&raw)) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_token_failed\",\"error\":"<<std::to_string(GetLastError())<<"}"<<std::endl;
        return false;
    }
    AudioHandle token(raw);
    std::array<wchar_t,32768> path{};
    const auto length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
    if(!length||length==path.size()) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_path_failed\",\"error\":"<<std::to_string(GetLastError())<<"}"<<std::endl;
        return false;
    }
    const std::filesystem::path executable(path.data());
    const auto host=(executable.parent_path()/L"lhdc-host.exe").wstring();
    if(!std::filesystem::exists(host)) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_host_missing\",\"path\":"<<json_string(audio_utf8(host.c_str()))<<"}"<<std::endl;
        return false;
    }
    auto command=L"\""+host+L"\" "+argument;
    // The child reports its result through a file, because the standard
    // output of a process in the user session does not reach the service.
    // The file sits in the profile of the user, who is allowed to write it.
    DWORD profile_size=0;
    // The first call reports the size that the directory needs.
    GetUserProfileDirectoryW(token.get(),nullptr,&profile_size);
    if(!profile_size) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_profile_failed\",\"error\":"<<std::to_string(GetLastError())<<"}"<<std::endl;
        return false;
    }
    std::wstring profile_text(profile_size,L'\0');
    if(!GetUserProfileDirectoryW(token.get(),profile_text.data(),&profile_size)) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_profile_failed\",\"error\":"<<std::to_string(GetLastError())<<"}"<<std::endl;
        return false;
    }
    profile_text.resize(wcslen(profile_text.c_str()));
    const auto result=std::filesystem::path(profile_text)/L"AppData"/L"Local"/L"Temp"/
        (L"lhdc-media-"+std::to_wstring(GetCurrentProcessId())+L".json");
    command+=L" \""+result.wstring()+L"\"";
    // The result is written to the service log, so the outcome of the
    // request is recorded next to the event that caused it.
    PWSTR directory=nullptr;
    if(FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData,0,nullptr,&directory))) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_programdata_failed\",\"error\":"<<std::to_string(GetLastError())<<"}"<<std::endl;
        return false;
    }
    std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> memory(directory,&CoTaskMemFree);
    const auto log=std::filesystem::path(directory)/L"LHDC-Win"/L"service.jsonl";
    SECURITY_ATTRIBUTES attributes{sizeof(attributes),nullptr,TRUE};
    // The handle has to be inheritable, otherwise the child keeps an empty
    // standard output and its report never reaches the log.
    const auto handle=CreateFileW(log.c_str(),FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,&attributes);
    STARTUPINFOW startup{};startup.cb=sizeof(startup);
    startup.lpDesktop=const_cast<LPWSTR>(L"winsta0\\default");
    startup.dwFlags=STARTF_USESHOWWINDOW|STARTF_USESTDHANDLES;
    startup.wShowWindow=SW_HIDE;
    startup.hStdInput=GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput=handle;startup.hStdError=handle;
    PROCESS_INFORMATION process{};
    const auto created=CreateProcessAsUserW(token.get(),host.c_str(),command.data(),nullptr,nullptr,TRUE,
        CREATE_NO_WINDOW|STARTF_USESTDHANDLES,nullptr,executable.parent_path().c_str(),&startup,&process);
    const auto error=GetLastError();
    const auto log_handle=handle;
    if(handle!=INVALID_HANDLE_VALUE) CloseHandle(handle);
    if(!created) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_user_process_failed\",\"error\":"<<std::to_string(error)<<"}"<<std::endl;
        return false;
    }
    // The result of the request is written by the child, so the outcome is
    // known before the request is reported as done.
    WaitForSingleObject(process.hProcess,15000);
    DWORD code=0;
    GetExitCodeProcess(process.hProcess,&code);
    CloseHandle(process.hThread);CloseHandle(process.hProcess);
    std::ifstream report(result,std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(report)),std::istreambuf_iterator<char>());
    report.close();
    std::error_code ignored;
    std::filesystem::remove(result,ignored);
    std::osyncstream(std::cout)<<"{\"event\":\"media_user_process\",\"argument\":"<<json_string(audio_utf8(argument))
        <<",\"exit_code\":"<<code<<",\"log_handle\":"<<(log_handle==INVALID_HANDLE_VALUE?"invalid":"valid")<<"}"<<std::endl;
    if(!content.empty()) {
        while(!content.empty()&&(content.back()=='\n'||content.back()=='\r')) content.pop_back();
        std::osyncstream(std::cout)<<content<<std::endl;
    }
    return code==0;
}
// Work the media loop used to do inline once a second while it streams.
//
// The media thread encodes and submits a packet about every 5 ms from 600
// kbps up. Anything else it waits on delays the next submission, and once the
// delay passes the depth of the PCM queue the reader trims audio. Three jobs
// ran on it in the report step:
//
// - The driver statistics query. The transport driver forwarded it into the
//   media queue, which presents at most four requests; with four transfers in
//   flight the query waited behind every send queued ahead of it. Field logs
//   show the report step taking up to 841 ms in congested sessions.
// - The spatial audio policy, a COM walk of the endpoint property store
//   (up to 14 ms).
// - Three registry reads for the requested profile, adaptive mode and
//   capability revision.
//
// This thread does all three and publishes the latest results. The media
// thread only copies a snapshot under a short lock.
class StreamHousekeeping {
public:
    struct Snapshot {
        Profile requested{};
        bool adaptive=false;
        std::uint32_t revision=0;
        // A settings read that failed. The media thread rethrows it, so a
        // broken profile ends the session exactly as it did inline.
        std::exception_ptr settings_error;
        LHDC_INFO link{};
        bool link_known=false;
        std::int64_t max_link_query_us=0,max_spatial_us=0,max_settings_us=0;
    };
    StreamHousekeeping(MediaSession& session,Profile requested,bool adaptive,std::uint32_t revision):session_(session) {
        latest_.requested=requested;latest_.adaptive=adaptive;latest_.revision=revision;
        worker_=std::jthread([this](std::stop_token stop){ run(stop); });
    }
    ~StreamHousekeeping() { stop(); }
    StreamHousekeeping(const StreamHousekeeping&)=delete;
    StreamHousekeeping& operator=(const StreamHousekeeping&)=delete;
    void stop() {
        if(!worker_.joinable()) return;
        worker_.request_stop();
        wake_.notify_all();
        worker_.join();
    }
    void publish(Profile profile,unsigned bitrate) {
        {
            std::lock_guard lock(mutex_);
            pending_=Publication{profile,bitrate};
        }
        wake_.notify_one();
    }
    Snapshot snapshot() const { std::lock_guard lock(mutex_); return latest_; }
private:
    struct Publication { Profile profile; unsigned bitrate; };
    std::optional<Publication> pending_,published_;
    void write_status(const Publication& next) {
        if (!next.bitrate) publish_active_bitrate(0);
        else {
            const auto& p=next.profile;
            const bool starting=!published_ || !published_->bitrate;
            if (starting || p.sample_rate!=published_->profile.sample_rate || p.bits!=published_->profile.bits)
                publish_active_format(p.sample_rate,p.bits);
            if (starting || p.kbps!=published_->profile.kbps) publish_active_ceiling(p.kbps);
            if (starting || next.bitrate!=published_->bitrate) publish_active_bitrate(next.bitrate);
        }
        published_=next;
    }
    void run(std::stop_token stop) {
        // The spatial policy is a COM call, so this thread needs an apartment.
        std::optional<ComApartment> apartment;
        try { apartment.emplace(COINIT_MULTITHREADED); } catch(const std::exception&) {}
        auto next_spatial=std::chrono::steady_clock::now();
        while(!stop.stop_requested()) {
            const auto settings_started=std::chrono::steady_clock::now();
            Profile requested{};bool adaptive=false;std::uint32_t revision=0;std::exception_ptr error;
            try { requested=service_profile();adaptive=adaptive_bitrate_enabled();revision=capability_revision(); }
            catch(...) { error=std::current_exception(); }
            const auto settings_us=elapsed(settings_started);
            const auto link_started=std::chrono::steady_clock::now();
            LHDC_INFO link{};bool link_known=false;
            try { link=session_.channel_info();link_known=true; } catch(const std::exception&) {}
            const auto link_us=elapsed(link_started);
            std::int64_t spatial_us=0;
            if(apartment && std::chrono::steady_clock::now()>=next_spatial) {
                next_spatial=std::chrono::steady_clock::now()+std::chrono::seconds(2);
                const auto spatial_started=std::chrono::steady_clock::now();
                apply_spatial_policy();
                spatial_us=elapsed(spatial_started);
            }
            {
                std::lock_guard lock(mutex_);
                if(error) latest_.settings_error=error;
                else { latest_.requested=requested;latest_.adaptive=adaptive;latest_.revision=revision; }
                latest_.link=link;latest_.link_known=link_known;
                latest_.max_settings_us=std::max(latest_.max_settings_us,settings_us);
                latest_.max_link_query_us=std::max(latest_.max_link_query_us,link_us);
                latest_.max_spatial_us=std::max(latest_.max_spatial_us,spatial_us);
            }
            std::unique_lock lock(mutex_);
            // Status changes must not trigger additional driver or COM polls.
            const auto next_poll=std::chrono::steady_clock::now()+std::chrono::seconds(1);
            while (!stop.stop_requested() && std::chrono::steady_clock::now()<next_poll) {
                if (!wake_.wait_until(lock,stop,next_poll,[this]{ return pending_.has_value(); })) break;
                const auto next=*pending_;
                pending_.reset();
                lock.unlock();
                try { write_status(next); }
                catch (...) {
                    published_.reset();
                    lock.lock();
                    latest_.settings_error=std::current_exception();
                    break;
                }
                lock.lock();
            }
        }
    }
    static std::int64_t elapsed(std::chrono::steady_clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
    }
    MediaSession& session_;
    mutable std::mutex mutex_;
    std::condition_variable_any wake_;
    Snapshot latest_;
    std::jthread worker_;
};
// A stream that the link dropped leaves the media playing. Once the endpoint
// is marked disconnected Windows moves that media to the next output, the
// speakers, so the pause has to land first. The caller waits for it, but not
// for longer than a pause normally takes: a hung user session must not keep
// the endpoint connected.
void pause_media_on_disconnect() {
    if(!pause_on_disconnect_enabled()) return;
    const auto started=std::chrono::steady_clock::now();
    auto task=std::make_shared<std::packaged_task<bool()>>([]{ return run_as_user(L"pause-media"); });
    auto result=task->get_future();
    std::thread([task]{ (*task)(); }).detach();
    if(result.wait_for(std::chrono::seconds(3))!=std::future_status::ready) {
        std::osyncstream(std::cerr)<<"{\"event\":\"media_pause_on_disconnect\",\"paused\":false,\"error\":\"The pause did not finish within 3 s\"}"<<std::endl;
        return;
    }
    const bool reached=result.get();
    std::osyncstream(reached?std::cout:std::cerr)<<"{\"event\":\"media_pause_on_disconnect\",\"user_session_reached\":"<<(reached?"true":"false")
        <<",\"elapsed_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count()<<"}"<<std::endl;
}
void transfer(DirectPcm& pcm,HANDLE stop,Profile profile,const HfpWatcher& hfp,bool& played) {
    AudioTask priority; Pacer pacer;
    auto quality=profile;
    const auto revision=capability_revision();
    // Prepare and verify the requested codec while idle. Keep one signal
    // reader, and open media only after an actual render stream arrives.
    const auto control_started=std::chrono::steady_clock::now();
    MediaSession session(target_device().address,profile);
    session.discover();
    const auto& caps=session.peer_capabilities();
    const auto saved=RegSetKeyValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\LHDC-Win",L"PeerCapabilities",REG_BINARY,caps.data(),static_cast<DWORD>(caps.size()));
    if (saved!=ERROR_SUCCESS) throw std::runtime_error("Peer capability cache write failed, Win32="+std::to_string(saved));
    const auto& instance=target_device().instance;
    const auto saved_instance=RegSetKeyValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\LHDC-Win",L"PeerDeviceInstance",REG_SZ,instance.c_str(),static_cast<DWORD>((instance.size()+1)*sizeof(wchar_t)));
    if (saved_instance!=ERROR_SUCCESS) throw WindowsError("Peer device cache write",saved_instance);
    const auto saved_revision=RegSetKeyValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\LHDC-Win",L"PeerCapabilityRevision",REG_DWORD,&revision,sizeof(revision));
    if(saved_revision!=ERROR_SUCCESS) throw WindowsError("Peer capability revision write",saved_revision);
    session.configure(profile);
    const auto control_ready=std::chrono::steady_clock::now();
    const auto control_ms=std::chrono::duration_cast<std::chrono::milliseconds>(control_ready-control_started).count();
    std::osyncstream(std::cout)<<"{\"event\":\"media_control_ready\",\"prepare_ms\":"<<control_ms
        <<",\"configuration_prepared\":true,\"sample_rate\":"<<profile.sample_rate<<",\"bits\":"<<profile.bits<<",\"target_kbps\":"<<profile.kbps<<"}"<<std::endl;
    LHDC_PCM_STATE state{};
    auto next_hfp_check=std::chrono::steady_clock::now();
    while (!stopped(stop)) {
        session.check();
        if (!same(quality,service_profile()) || revision!=capability_revision()) return;
        state=pcm.state();
        if (state.Running) break;
        if(std::chrono::steady_clock::now()>=next_hfp_check) {
            if(hfp.active() || !bluetooth_connected(target_device().address)) return;
            next_hfp_check=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
        }
        session.poll_idle();
    }
    if (stopped(stop)) return;
    session.check();
    if (state.Channels!=2 || state.BlockAlign!=2*(state.Bits/8)) throw std::runtime_error("Direct PCM requires interleaved stereo");
    // Prepare from the user's requested format, not transient idle probes.
    // Reconfigure if this render epoch actually requires a different codec.
    profile=follow_pcm(quality,state.SampleRate,state.Bits,state.FloatingPoint!=0);
    const auto preparing=std::chrono::steady_clock::now();
    std::osyncstream(std::cout)<<"{\"event\":\"direct_audio_prepare\",\"epoch\":"<<state.Epoch
        <<",\"input_sample_rate\":"<<state.SampleRate<<",\"input_bits\":"<<state.Bits
        <<",\"idle_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(preparing-control_ready).count()<<"}"<<std::endl;
    const bool configuration_reused=session.configured_for(profile);
    session.configure(profile);
    session.open_media();
    const auto configured_at=std::chrono::steady_clock::now();
    const auto media_mtu=session.media_info().OutMtu;
    const auto saved_mtu=RegSetKeyValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\LHDC-Win",L"PeerMediaMtu",REG_DWORD,&media_mtu,sizeof(media_mtu));
    if(saved_mtu!=ERROR_SUCCESS) throw WindowsError("Media MTU cache write",saved_mtu);
    auto adaptive=adaptive_bitrate_enabled();
    // The encoder fills this much of each packet; the controller uses it to
    // tell which bitrate steps change the packet rate.
    const auto payload_mtu=static_cast<std::uint32_t>(media_mtu-media_header_bytes);
    BitrateControl bitrate_control(profile,adaptive,clock_ms(),payload_mtu);
    auto encoding_profile=profile;
    encoding_profile.kbps=bitrate_control.bitrate();
    Encoder encoder(encoding_profile,payload_mtu);
    Packetizer packetizer(session.media_info().OutMtu,encoder.block_samples());
    const std::size_t byte_rate=static_cast<std::size_t>(profile.sample_rate)*2*(profile.bits/8);
    const auto preroll_bytes=byte_rate*pcm_preroll_ms/1000;
    // Start can wait for the peer while Windows continues producing PCM.
    // Complete that exchange before discarding stale startup data and preroll.
    const auto configured=pcm.state();
    if(stopped(stop) || !configured.Running || configured.Epoch!=state.Epoch || hfp.active() ||
        !same(quality,service_profile()) || revision!=capability_revision()) return;
    const auto start_requested_at=std::chrono::steady_clock::now();
    session.start(encoder.block_samples());
    const auto stream_started_at=std::chrono::steady_clock::now();
    // Preserve the beginning of a newly started render stream. Discard only
    // stale backlog accumulated while negotiating or restarting the encoder.
    const auto pending=pcm.state();
    if(!pending.Running || pending.Epoch!=state.Epoch) return;
    const bool reset_startup=pending.DroppedBytes || pending.BufferedBytes>static_cast<std::uint64_t>(pending.SampleRate)*pending.BlockAlign/10;
    std::osyncstream(std::cout)<<"{\"event\":\"media_startup_complete\",\"epoch\":"<<state.Epoch
        <<",\"setup_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-preparing).count()
        <<",\"control_prepare_ms\":"<<control_ms
        <<",\"configuration_reused\":"<<(configuration_reused?"true":"false")
        <<",\"configure_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(configured_at-preparing).count()
        <<",\"pre_start_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(start_requested_at-configured_at).count()
        <<",\"start_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(stream_started_at-start_requested_at).count()
        <<",\"startup_reset_requested\":"<<(reset_startup?"true":"false")
        <<",\"buffered_bytes\":"<<pending.BufferedBytes<<",\"kernel_dropped_bytes\":"<<pending.DroppedBytes<<"}"<<std::endl;
    if (reset_startup) pcm.reset();
    PcmReader reader([&](std::size_t count){return pcm.read(count);},[&]{pcm.reset();},state,profile);
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    auto started=std::chrono::steady_clock::now();
    std::uint64_t frames=0,packets=0,bytes=0,nonzero_blocks=0,report_packets=0;
    std::uint64_t discarded_frames=0,encoder_discarded_samples=0;
    std::uint64_t send_stalls=0;
    // The cost of the call-state poll. It runs on the watcher's own thread, so
    // this is what the poll costs, not what it costs the media thread.
    std::int64_t max_hfp_check_us=0;
    std::int64_t max_send_us=0,max_submit_us=0,max_io_wait_us=0,max_completion_us=0,max_pending_age_us=0,max_encode_us=0,max_wait_us=0,max_report_us=0,max_profile_us=0,max_state_us=0,max_log_us=0;
    auto elapsed_us=[](auto start) { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count(); };
    while (!stopped(stop)) {
        const auto input=reader.stats();
        if(input.epoch_changed) return;
        if(input.queue.queued>=preroll_bytes) break;
        if(input.finished) return;
        if (std::chrono::steady_clock::now()>deadline) throw std::runtime_error("Direct PCM preroll timeout");
        if (WaitForSingleObject(stop,2)==WAIT_OBJECT_0) return;
    }
    if (stopped(stop)) return;
    // Dropped PCM is already removed by the reader. Resume at real time;
    // backdating by queued samples would burst old packets into the headset.
    auto pace_origin=[&] {
        return std::chrono::steady_clock::now()-std::chrono::nanoseconds(frames*encoder.block_samples()*1000000000ull/profile.sample_rate);
    };
    started=pace_origin(); auto report=std::chrono::steady_clock::now();
    std::vector<std::uint8_t> block(encoder.block_bytes());
    bitrate_control=BitrateControl(profile,adaptive,clock_ms(),payload_mtu);
    played=true;
    std::osyncstream(std::cout) << "{\"event\":\"direct_audio_started\",\"source\":\"WaveRT\",\"sample_rate\":" << profile.sample_rate << ",\"bits\":" << profile.bits << ",\"kbps\":" << encoder.bitrate()
        << ",\"ceiling_kbps\":"<<profile.kbps<<",\"adaptive_bitrate\":"<<(adaptive?"true":"false")
        << ",\"preroll_ms\":"<<pcm_preroll_ms
        << ",\"input_sample_rate\":" << state.SampleRate << ",\"input_bits\":" << state.Bits << ",\"input_float\":" << (state.FloatingPoint?"true":"false")
        << ",\"media_send_window\":" << LHDC_MEDIA_SEND_WINDOW << ",\"resampling\":false}" << std::endl;
    ProgressLog progress(std::cout);
    StreamHousekeeping housekeeping(session,quality,adaptive,revision);
    housekeeping.publish(profile,encoder.bitrate());
    MediaPressure pressure;
    std::uint64_t previous_recoveries=0;
    auto apply_bitrate=[&](unsigned desired,double queue_ms,std::int64_t age_us,std::uint64_t dropped) {
        if(desired==encoder.bitrate()) return;
        const auto previous=encoder.bitrate();
        encoder.set_bitrate(desired);
        housekeeping.publish(profile,desired);
        std::osyncstream(std::cout)<<"{\"event\":\"codec_bitrate_changed\",\"previous_kbps\":"<<previous
            <<",\"kbps\":"<<desired<<",\"adaptive_bitrate\":"<<(adaptive?"true":"false")
            <<",\"reason\":\""<<BitrateControl::name(bitrate_control.reason())<<"\""
            <<",\"stream_us\":"<<elapsed_us(stream_started_at)
            <<",\"queue_ms\":"<<queue_ms<<",\"pending_age_us\":"<<age_us<<",\"dropped_bytes_total\":"<<dropped<<",\"restart\":false}"<<std::endl;
    };
    // Session maxima hide when a stall happened; these reset every report so
    // a recovery can be matched to the second it occurred in.
    std::int64_t window_send_us=0,window_pending_age_us=0;
    std::int64_t window_gap_us=0;
    auto previous_submit=started;
    auto previous_duration=std::chrono::steady_clock::duration::zero();
    // A stream that carries only digital silence still takes the radio, and a
    // headphone connected to a phone as well then plays the phone with gaps.
    // Silence suspends the stream and the first audible block starts it again;
    // Start takes about 60 ms. When the headphones suspend the stream
    // themselves, another device took them over: the stream stays suspended
    // until this computer was quiet for a moment and plays again, instead of
    // taking them back while the other device plays.
    constexpr auto silence_suspend=std::chrono::milliseconds(3000);
    constexpr auto peer_quiet=std::chrono::milliseconds(1500);
    constexpr auto refused_retry=std::chrono::milliseconds(2000);
    const bool suspend_on_silence=suspend_on_silence_enabled();
    auto last_audible=std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point suspended_at{},peer_since{},next_resume{};
    std::uint64_t suspended_samples=0,suspensions=0,peer_suspensions=0,refused_resumes=0;
    bool peer_hold=false,peer_quiet_seen=false;
    while (!stopped(stop)) {
        if(std::chrono::steady_clock::now()>=next_hfp_check) {
            // The watcher polls the call state on its own thread, so reading it
            // here costs an atomic load instead of a COM enumeration on the
            // thread that submits the media packets.
            if(hfp.active()) break;
            next_hfp_check=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            max_hfp_check_us=std::max(max_hfp_check_us,hfp.last_poll_us());
        }
        session.check();
        const auto input=reader.stats();
        if(input.epoch_changed) break;
        std::uint64_t block_discarded_frames=0;
        if (!reader.pop(block,&block_discarded_frames)) {
            const auto empty=reader.stats();
            if(empty.finished) break;
            if (std::chrono::steady_clock::now()-empty.last_input>std::chrono::milliseconds(250)) throw std::runtime_error("Direct PCM producer stalled");
            if (WaitForSingleObject(stop,2)==WAIT_OBJECT_0) break;
            continue;
        }
        if(block_discarded_frames!=discarded_frames) {
            // PCM time continues across dropped samples. Keep RTP on that
            // timeline and discard any encoder frame buffered before the gap.
            const auto buffered=encoder.buffered_samples();
            const auto skipped=block_discarded_frames-discarded_frames+buffered;
            packetizer.skip_samples(skipped);
            encoding_profile.kbps=encoder.bitrate();
            encoder=Encoder(encoding_profile,session.media_info().OutMtu-media_header_bytes);
            encoder_discarded_samples+=buffered;
            discarded_frames=block_discarded_frames;
            started=pace_origin();
            previous_duration={};
            std::osyncstream(std::cout)<<"{\"event\":\"media_timeline_resync\",\"skipped_samples\":"<<skipped
                <<",\"encoder_discarded_samples\":"<<buffered<<"}"<<std::endl;
        }
        const auto block_at=std::chrono::steady_clock::now();
        const bool audible=std::any_of(block.begin(),block.end(),[](auto value){return value!=0;});
        if (audible) { ++nonzero_blocks; }
        if (session.media_suspended()) {
            suspended_samples+=encoder.block_samples();
            if (session.peer_suspended() && !peer_hold) {
                peer_hold=true; peer_quiet_seen=false; peer_since=block_at; suspended_at=block_at;
                ++peer_suspensions;
                housekeeping.publish(profile,0);
            }
            if (peer_hold && !audible && block_at-std::max(last_audible,peer_since)>=peer_quiet) peer_quiet_seen=true;
            if (audible) last_audible=block_at;
            if (!audible || (peer_hold && !peer_quiet_seen) || block_at<next_resume) continue;
            const auto resuming=std::chrono::steady_clock::now();
            if (!session.resume_media()) {
                ++refused_resumes;
                next_resume=std::chrono::steady_clock::now()+refused_retry;
                std::osyncstream(std::cout)<<"{\"event\":\"media_resume_refused\",\"peer_hold\":"<<(peer_hold?"true":"false")<<"}"<<std::endl;
                continue;
            }
            // This block is encoded; the samples before it were skipped. RTP
            // time continues across them, and the encoder drops the silence
            // it buffered before the suspend.
            suspended_samples-=encoder.block_samples();
            const auto buffered=encoder.buffered_samples();
            packetizer.skip_samples(suspended_samples+buffered);
            encoding_profile.kbps=encoder.bitrate();
            encoder=Encoder(encoding_profile,payload_mtu);
            std::osyncstream(std::cout)<<"{\"event\":\"media_resumed\",\"reason\":"<<(peer_hold?"\"audio_after_peer_suspend\"":"\"audio\"")
                <<",\"suspended_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(resuming-suspended_at).count()
                <<",\"start_ms\":"<<std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-resuming).count()
                <<",\"skipped_samples\":"<<suspended_samples+buffered<<",\"kbps\":"<<encoder.bitrate()<<"}"<<std::endl;
            suspended_samples=0; peer_hold=false; peer_quiet_seen=false;
            bitrate_control.reset_observations(clock_ms(),reader.stats().dropped_bytes());
            started=pace_origin();
            previous_duration={};
            pressure.reset();
            previous_recoveries=reader.stats().recoveries();
            housekeeping.publish(profile,encoder.bitrate());
        } else if (audible) {
            last_audible=block_at;
        } else if (suspend_on_silence && block_at-last_audible>=silence_suspend) {
            session.suspend_media();
            ++suspensions;
            suspended_at=block_at;
            suspended_samples=encoder.block_samples();
            housekeeping.publish(profile,0);
            std::osyncstream(std::cout)<<"{\"event\":\"media_suspended\",\"reason\":\"silence\",\"silent_ms\":"
                <<std::chrono::duration_cast<std::chrono::milliseconds>(block_at-last_audible).count()<<"}"<<std::endl;
            continue;
        }
        // A partially buffered SDU must finish at its original bitrate.
        if (adaptive && !encoder.buffered_samples()) {
            const auto preflight=session.pressure();
            if (preflight.near_full) {
                const auto current=reader.stats();
                const double depth=1000.0*current.queue.queued/byte_rate;
                const auto desired=bitrate_control.before_packet(clock_ms(),depth,current.dropped_bytes(),
                                                                 preflight.age_us/1000.0,true);
                apply_bitrate(desired,depth,preflight.age_us,current.dropped_bytes());
            }
        }
        const auto encode_started=std::chrono::steady_clock::now();
        const auto packet=encoder.encode(block);
        max_encode_us=std::max(max_encode_us,elapsed_us(encode_started));
        const auto sdu=packetizer.pack(packet);
        if (sdu.empty()) continue;
        const auto wait_started=std::chrono::steady_clock::now();
        const auto nominal=started+std::chrono::nanoseconds(frames*encoder.block_samples()*1000000000ull/profile.sample_rate);
        pacer.wait_until(media_deadline(nominal,previous_submit,previous_duration));
        max_wait_us=std::max(max_wait_us,elapsed_us(wait_started));
        const auto send_started=std::chrono::steady_clock::now();
        const auto timing=session.send(sdu,packet.frames*encoder.block_samples());
        const auto send_us=elapsed_us(send_started);
        const auto submitted=std::chrono::steady_clock::now();
        const auto gap=previous_duration.count()?std::chrono::duration_cast<std::chrono::microseconds>(submitted-previous_submit).count():0;
        window_gap_us=std::max(window_gap_us,gap);
        const auto after_send=reader.stats();
        if (pressure.update(gap,std::chrono::duration_cast<std::chrono::microseconds>(previous_duration).count(),
                            timing.pending_age_us,timing.window_blocked,after_send.recoveries()>previous_recoveries)) {
            std::osyncstream(std::cout)<<"{\"event\":\"media_pressure\",\"packet\":"<<(packets+1)
                <<",\"gap_us\":"<<gap<<",\"pending_age_us\":"<<timing.pending_age_us
                <<",\"queue_ms\":"<<1000.0*after_send.queue.queued/byte_rate
                <<",\"recoveries\":"<<after_send.recoveries()<<"}"<<std::endl;
        }
        previous_recoveries=after_send.recoveries();
        previous_submit=submitted;
        previous_duration=std::chrono::nanoseconds(packet.frames*encoder.block_samples()*1000000000ull/profile.sample_rate);
        max_send_us=std::max(max_send_us,send_us);
        max_submit_us=std::max(max_submit_us,timing.submit_us);
        max_io_wait_us=std::max(max_io_wait_us,timing.wait_us);
        max_completion_us=std::max(max_completion_us,timing.completion_us);
        max_pending_age_us=std::max(max_pending_age_us,timing.pending_age_us);
        window_send_us=std::max(window_send_us,send_us);
        window_pending_age_us=std::max(window_pending_age_us,timing.pending_age_us);
        constexpr std::int64_t send_stall_warning_us=100000;
        if(send_us>=send_stall_warning_us) {
            ++send_stalls;
            std::osyncstream(std::cout)<<"{\"event\":\"media_send_stall\",\"send_us\":"<<send_us
                <<",\"packet\":"<<(packets+1)<<",\"elapsed_ms\":"<<elapsed_us(stream_started_at)/1000
                <<",\"submit_us\":"<<timing.submit_us<<",\"io_wait_us\":"<<timing.wait_us<<",\"completion_us\":"<<timing.completion_us
                <<",\"pending_age_us\":"<<timing.pending_age_us<<",\"io_pending\":"<<(timing.pending?"true":"false")<<"}"<<std::endl;
        }
        frames+=packet.frames; ++packets; bytes+=sdu.size();
        if (std::chrono::steady_clock::now()-report>=std::chrono::seconds(1)) {
            const auto report_started=std::chrono::steady_clock::now();
            // Settings, link statistics and the spatial policy come from the
            // housekeeping thread; nothing here waits on the driver, COM or
            // the registry.
            const auto house=housekeeping.snapshot();
            if(house.settings_error) std::rethrow_exception(house.settings_error);
            const auto requested=house.requested;
            if (requested.sample_rate!=quality.sample_rate || requested.bits!=quality.bits || revision!=house.revision) break;
            const auto requested_adaptive=house.adaptive;
            if (!same(quality,requested) || requested_adaptive!=adaptive) {
                if(requested.kbps<quality.kbps && (reader.stats().recoveries()!=0 || send_stalls!=0)) {
                    std::osyncstream(std::cout)<<"{\"event\":\"media_session_restart\",\"reason\":\"lower_ceiling_after_congestion\",\"previous_ceiling_kbps\":"<<quality.kbps
                        <<",\"ceiling_kbps\":"<<requested.kbps<<"}"<<std::endl;
                    break;
                }
                const auto selected=follow_pcm(requested,state.SampleRate,state.Bits,state.FloatingPoint!=0);
                if (!session.supports_bitrate(selected)) break;
                adaptive=requested_adaptive;
                const auto changed_at=clock_ms();
                bitrate_control=BitrateControl(selected,adaptive,changed_at,payload_mtu);
                bitrate_control.reset_observations(changed_at,after_send.dropped_bytes());
                profile=selected; quality=requested;
                housekeeping.publish(profile,encoder.bitrate());
                std::osyncstream(std::cout)<<"{\"event\":\"codec_bitrate_settings\",\"ceiling_kbps\":"<<profile.kbps
                    <<",\"adaptive_bitrate\":"<<(adaptive?"true":"false")<<"}"<<std::endl;
            }
            max_profile_us=std::max(max_profile_us,elapsed_us(report_started));
            const auto state_started=std::chrono::steady_clock::now();
            const auto capture=reader.stats();
            const auto& info=capture.state;
            max_state_us=std::max(max_state_us,elapsed_us(state_started));
            const auto log_started=std::chrono::steady_clock::now();
            const auto queue_ms=1000.0*capture.queue.queued/byte_rate;
            const auto latency_ms=pipeline_latency_ms(encoder.bitrate(),queue_ms,timing.pending_age_us);
            // Driver-side view of the Bluetooth path: the negotiated link mode,
            // the in-flight transfer limit and how long a transfer really took.
            // Read by the housekeeping thread, at most about a second old.
            const auto& link=house.link;
            const bool link_known=house.link_known;
            std::ostringstream snapshot;
            snapshot << "{\"event\":\"direct_audio_progress\",\"kbps\":"<<encoder.bitrate()<<",\"packets\":" << packets << ",\"bytes\":" << bytes << ",\"nonzero_blocks\":" << nonzero_blocks
                << ",\"stream_us\":" << std::chrono::duration_cast<std::chrono::microseconds>(report_started-stream_started_at).count()
                << ",\"frames\":" << frames << ",\"out_mtu\":" << media_mtu << ",\"sample_rate\":" << profile.sample_rate
                << ",\"link_known\":" << (link_known?"true":"false")
                << ",\"queue_ms\":" << queue_ms << ",\"queue_limit_ms\":"<<pcm_queue_duration_ms<<",\"queue_high_water_bytes\":"<<capture.queue.high_water
                << ",\"pipeline_latency_ms\":"<<latency_ms
                << ",\"buffered_bytes\":" << info.BufferedBytes << ",\"produced_bytes\":" << info.ProducedBytes
                << ",\"dropped_bytes\":" << info.DroppedBytes << ",\"dropped_bytes_total\":" << capture.dropped_bytes()+encoder_discarded_samples*2*(profile.bits/8) << ",\"overrun_recoveries\":" << capture.overrun_recoveries << ",\"latency_recoveries\":" << capture.latency_recoveries
                << ",\"timeline_skipped_samples\":"<<discarded_frames+encoder_discarded_samples
                << ",\"encoder_discarded_pcm_bytes_total\":"<<encoder_discarded_samples*2*(profile.bits/8)
                << ",\"kernel_dropped_bytes_total\":"<<capture.kernel_dropped_bytes<<",\"discarded_pcm_bytes_total\":"<<capture.discarded_bytes
                << ",\"max_send_us\":" << max_send_us << ",\"max_submit_us\":"<<max_submit_us<<",\"max_io_wait_us\":"<<max_io_wait_us<<",\"max_completion_us\":"<<max_completion_us
                << ",\"pending_age_us\":"<<timing.pending_age_us<<",\"max_pending_age_us\":"<<max_pending_age_us
                <<",\"pressure_episodes\":"<<pressure.episodes<<",\"window_blocked_packets\":"<<pressure.blocked<<",\"late_packets\":"<<pressure.late
                <<",\"pcm_soft_trims\":"<<capture.soft_trims<<",\"pcm_deep_trims\":"<<capture.deep_trims
                << ",\"send_stalls\":"<<send_stalls<<",\"max_hfp_check_us\":"<<max_hfp_check_us<<",\"max_read_gap_us\":" << capture.max_read_gap_us << ",\"max_read_us\":" << capture.max_read_us
                << ",\"acl_mode\":" << (link_known?link.AclMode:0u)
                << ",\"inflight_brbs\":" << (link_known?link.InflightBrbs:0u)
                << ",\"driver_pending\":" << (link_known?link.PendingRequests:0u)
                << ",\"brb_max_latency_us\":" << (link_known?link.MaxBrbLatencyUs:0ull)
                << ",\"brb_last_latency_us\":" << (link_known?link.LastBrbLatencyUs:0ull)
                << ",\"brb_completions\":" << (link_known?link.BrbCompletions:0ull)
                << ",\"max_encode_us\":" << max_encode_us << ",\"max_wait_us\":" << max_wait_us << ",\"max_report_us\":" << max_report_us << ",\"max_profile_us\":" << max_profile_us << ",\"max_state_us\":" << max_state_us << ",\"max_log_us\":" << max_log_us
                << ",\"window_send_us\":" << window_send_us << ",\"window_pending_age_us\":" << window_pending_age_us
                << ",\"window_submit_gap_us\":" << window_gap_us
                << ",\"max_link_query_us\":" << house.max_link_query_us << ",\"max_spatial_us\":" << house.max_spatial_us
                << ",\"max_settings_us\":" << house.max_settings_us << ",\"hfp_poll_failures\":" << hfp.poll_failures()
                << ",\"packets_per_second\":" << (packets-report_packets)*1000000.0/std::max<std::int64_t>(1,std::chrono::duration_cast<std::chrono::microseconds>(report_started-report).count())
                << "}";
            progress.submit(snapshot.str());
            report_packets=packets;
            window_send_us=0;window_pending_age_us=0;window_gap_us=0;
            max_log_us=std::max(max_log_us,elapsed_us(log_started));
            max_report_us=std::max(max_report_us,elapsed_us(report_started));
            report=std::chrono::steady_clock::now();
        }
        const auto queue_ms=1000.0*after_send.queue.queued/byte_rate;
        if (adaptive)
            started-=queue_pace_advance(previous_duration,submitted-nominal,queue_ms,timing.pending_age_us,timing.window_blocked);
        const auto desired=bitrate_control.observe(clock_ms(),queue_ms,after_send.dropped_bytes(),timing.pending_age_us/1000.0);
        apply_bitrate(desired,queue_ms,timing.pending_age_us,after_send.dropped_bytes());
    }
    reader.stop();
    housekeeping.stop();
    const auto capture=reader.stats();
    progress.finish();
    const auto finished=session.finish();
    std::osyncstream(std::cout) << "{\"event\":\"direct_audio_complete\",\"packets\":" << packets << ",\"bytes\":" << bytes << ",\"completed_bytes\":" << finished.bytes
        << ",\"nonzero_blocks\":" << nonzero_blocks << ",\"dropped_bytes_total\":" << capture.dropped_bytes()+encoder_discarded_samples*2*(profile.bits/8) << ",\"overrun_recoveries\":" << capture.overrun_recoveries << ",\"latency_recoveries\":" << capture.latency_recoveries
        << ",\"timeline_skipped_samples\":"<<discarded_frames+encoder_discarded_samples
        << ",\"encoder_discarded_pcm_bytes_total\":"<<encoder_discarded_samples*2*(profile.bits/8)
        << ",\"kernel_dropped_bytes_total\":"<<capture.kernel_dropped_bytes<<",\"discarded_pcm_bytes_total\":"<<capture.discarded_bytes<<",\"queue_limit_ms\":"<<pcm_queue_duration_ms<<",\"queue_high_water_bytes\":"<<capture.queue.high_water
        << ",\"max_read_gap_us\":"<<capture.max_read_gap_us
        << ",\"max_send_us\":"<<max_send_us<<",\"max_submit_us\":"<<max_submit_us<<",\"max_io_wait_us\":"<<max_io_wait_us<<",\"max_completion_us\":"<<max_completion_us
        << ",\"max_pending_age_us\":"<<max_pending_age_us
        <<",\"pressure_episodes\":"<<pressure.episodes<<",\"window_blocked_packets\":"<<pressure.blocked<<",\"late_packets\":"<<pressure.late
        <<",\"pcm_soft_trims\":"<<capture.soft_trims<<",\"pcm_deep_trims\":"<<capture.deep_trims
        << ",\"send_stalls\":"<<send_stalls<<",\"max_hfp_check_us\":"<<max_hfp_check_us
        << ",\"silence_suspensions\":"<<suspensions<<",\"peer_suspensions\":"<<peer_suspensions<<",\"refused_resumes\":"<<refused_resumes
        << ",\"pending_signal\":" << finished.pending_signal << ",\"pending_media\":" << finished.pending_media
        << ",\"pending_avrcp\":" << finished.pending_avrcp << "}" << std::endl;
}
}
void serve_audio(HANDLE stop,unsigned duration_seconds) {
    ComApartment apartment(COINIT_MULTITHREADED);
    std::unique_ptr<HfpWatcher> hfp;
    bool was_hfp=false;
    // A link that drops while a stream plays, or within a few seconds after a
    // stream ended, leaves the media playing. The stream may end on its own
    // first: the headphones vanish, the render stream stops, and only then
    // does the Bluetooth stack report the device as gone. So every stream
    // that played arms the pause for a short window, and the pause fires when
    // the link is reported down inside it.
    constexpr auto pause_window=std::chrono::seconds(10);
    std::optional<std::chrono::steady_clock::time_point> pause_armed_until;
    auto next_spatial_policy=std::chrono::steady_clock::now();
    publish_active_bitrate(0);
    const auto started=std::chrono::steady_clock::now();
    // The media session broker belongs to the user session, so the probe runs
    // with the token of the user who owns it. The report shows whether the
    // machine has a media session that a lost link can pause.
    std::thread([]{ run_as_user(L"media-session"); }).detach();
    std::jthread duration;
    if (duration_seconds) duration=std::jthread([&](std::stop_token token) {
        while (!token.stop_requested() && !stopped(stop)) {
            if (std::chrono::steady_clock::now()-started>=std::chrono::seconds(duration_seconds)) { SetEvent(stop); return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    // Pauses the media when the armed window sees the link go down. Runs
    // before the endpoint is marked disconnected.
    auto pause_if_lost=[&](bool connected) {
        if (!pause_armed_until) return;
        if (connected && std::chrono::steady_clock::now()<*pause_armed_until) return;
        const bool lost=!connected;
        pause_armed_until.reset();
        if (lost) pause_media_on_disconnect();
    };
    while (!stopped(stop)) {
        bool retry=true;
        bool played=false;
        try {
            const auto profile=service_profile();
            const bool connected=bluetooth_connected(target_device().address);
            pause_if_lost(connected);
            if (std::chrono::steady_clock::now()>=next_spatial_policy) {
                next_spatial_policy=std::chrono::steady_clock::now()+std::chrono::seconds(2);
                apply_spatial_policy();
            }
            sync_audio_connection(connected);
            if (connected) {
                claim_avrcp_controller();
                // Bluetooth devnodes can appear after the automatic service
                // starts. Initialize within the retry loop and rebuild watches
                // after a disconnect so they belong to the current endpoints.
                if (!hfp) hfp=std::make_unique<HfpWatcher>();
                const bool calling=hfp->active();
                if(calling!=was_hfp) {
                    was_hfp=calling;
                    std::osyncstream(std::cout)<<"{\"event\":\"hfp_state\",\"active\":"<<(calling?"true":"false")<<"}"<<std::endl;
                }
                if(calling) {
                    // Windows owns the unified endpoint's native HFP route.
                    if(WaitForSingleObject(stop,100)==WAIT_OBJECT_0) break;
                    continue;
                }
                const auto path=find_direct_pcm();
                if (path) {
                    DirectPcm pcm(*path);
                    transfer(pcm,stop,profile,*hfp,played);
                    retry=false;
                    if (played) pause_armed_until=std::chrono::steady_clock::now()+pause_window;
                }
            } else {
                hfp.reset();
                was_hfp=false;
            }
        } catch (const std::exception& error) {
            // Only a stream that played counts as a lost link. A failure while
            // the service waits for the headphones leaves the media alone.
            if (played) pause_armed_until=std::chrono::steady_clock::now()+pause_window;
            hfp.reset();
            was_hfp=false;
            std::cerr << "{\"event\":\"service_audio_error\",\"message\":" << json_string(error.what()) << "}" << std::endl;
        }
        publish_active_bitrate(0);
        if (!retry) continue;
        // While the pause is armed, watch the link closely: the pause has to
        // reach the player before the endpoint is marked disconnected and
        // Windows moves the media to the speakers.
        bool stopping=false;
        for (int slice=0;slice<10;++slice) {
            if (WaitForSingleObject(stop,100)==WAIT_OBJECT_0) { stopping=true; break; }
            if (!pause_armed_until) continue;
            try {
                if (!bluetooth_connected(target_device().address)) break;
            } catch (const std::exception&) { break; }
        }
        if (stopping) break;
    }
    publish_active_bitrate(0);
}
}
