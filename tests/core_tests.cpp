#include "avdtp/protocol.hpp"
#include "avdtp/lhdc_v5.hpp"
#include "codec/encoder.hpp"
#include "codec/bitrate_control.hpp"
#include "service/media_pressure.hpp"
#include "audio/wav.hpp"
#include "media/packetizer.hpp"
#include "avdtp/stream.hpp"
#include "transport/target.hpp"
#include <iostream>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <algorithm>
namespace av=lhdc::avdtp;
static unsigned checks=0;
static void require(bool value,const char* message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}
template<class F> static void rejects(F function,const char* message) {
    ++checks;
    try { function(); } catch (const std::exception&) { return; }
    throw std::runtime_error(message);
}
int main() {
    try {
        const std::wstring sink=L"BTHENUM\\{0000110b-0000-1000-8000-00805f9b34fb}";
        const auto vendor_instance=sink+L"_VID&00010001_PID&1234\\7&123&0&123456789abc_C00000000";
        const auto radio_instance=sink+L"_LOCALMFG&000f\\8&456&0&AABBCCDDEEFF_C00000000";
        require(lhdc::audio_sink_address(vendor_instance)==0x123456789abcull,"Audio Sink discovery accepts other vendor/product IDs");
        require(lhdc::audio_sink_address(radio_instance)==0xaabbccddeeffull,"Audio Sink discovery accepts radio-specific IDs");
        require(!lhdc::audio_sink_address(L"BTHENUM\\{0000110e-0000-1000-8000-00805f9b34fb}\\7&0&0&123456789ABC_C00000000"),"AVRCP is not an Audio Sink");
        require(!lhdc::audio_sink_address(sink+L"\\7&0&0&123456789ABZ_C00000000"),"Malformed Bluetooth address is not a target");
        require(!lhdc::audio_sink_address(sink+L"\\7&0&0&123456789ABC"),"A missing address boundary is rejected");
        std::vector<lhdc::TargetDevice> targets{
            {vendor_instance,0x123456789abc,L"Renamed headphones",L"",L"BthA2dp"},
            {radio_instance,0xaabbccddeeff,L"Another brand",L"",L"BthA2dp"}};
        require(!lhdc::target_index(targets,L""),"Multiple paired devices require a selection");
        require(lhdc::target_index(targets,radio_instance)==1,"An explicit instance selects its own device");
        require(!lhdc::target_index(targets,L"removed device"),"A missing saved device never redirects to another headphone");
        targets[0].service=L"lhdc-transport";
        require(lhdc::target_index(targets,L"")==0,"An existing LHDC binding remains the default");
        targets[1].service=L"lhdc-transport";
        require(!lhdc::target_index(targets,L""),"Multiple LHDC bindings are ambiguous");
        targets.resize(1);
        require(lhdc::target_index(targets,L"")==0,"A single paired Audio Sink can be selected automatically");
        {
            lhdc::MediaPressure pressure;
            require(!pressure.update(5000,5000,140000,false,false),"Ignore isolated completion spike");
            require(pressure.update(30076,5000,206086,true,false),"Catch accumulated transport stalls");
            require(!pressure.update(27000,5000,157000,true,true),"Count a single pressure episode");
            pressure.update(5000,5000,10000,false,false);
            for (int i=0;i<3;++i) require(pressure.update(12000,5000,45000,false,false)==(i==2),"Detect repeated late packets");
            require(pressure.episodes==2 && pressure.blocked==2 && pressure.late==5,"Pressure counter mismatch");
        }
        using Reason=lhdc::BitrateControl::Reason;
        // Feed 100 ms samples with a constant cumulative loss counter.
        auto run=[](lhdc::BitrateControl& control,std::uint64_t from,std::uint64_t to,double queue_ms,double pending_ms,std::uint64_t dropped=0) {
            auto rate=control.bitrate();
            for (auto now=from;now<=to;now+=100) rate=control.observe(now,queue_ms,dropped,pending_ms);
            return rate;
        };
        lhdc::BitrateControl fixed({48000,24,1000},false);
        require(fixed.observe(1000,300,10000,500)==1000,"Fixed bitrate never drops automatically");
        lhdc::BitrateControl adaptive({48000,24,1000},true);
        require(adaptive.bitrate()==1000,"Adaptive bitrate starts at the rate the user chose");
        require(adaptive.observe(100,40,0,0)==1000 && adaptive.observe(200,40,0,200)==1000,"A single delayed send with a steady queue does not lower bitrate");
        require(adaptive.observe(300,40,0,50)==1000 && adaptive.observe(400,40,0,0)==1000,"Backlog that clears within 300 ms does not lower bitrate");
        require(adaptive.observe(500,40,0,50)==1000 && adaptive.observe(600,40,0,50)==1000 && adaptive.observe(700,40,0,0)==1000,"Backlog must be sustained");
        require(adaptive.observe(800,40,0,50)==1000 && adaptive.observe(900,40,0,50)==1000 && adaptive.observe(1000,40,0,50)==900,"Backlog for 300 ms lowers one level");
        require(adaptive.reason()==Reason::backlog,"The step down names send backlog");
        require(run(adaptive,1100,1800,40,50)==900,"The backlog of the last step does not cost a second one while it settles");
        require(adaptive.observe(1900,40,0,50)==800,"Without a known MTU, congestion that goes on costs one more step");
        require(run(adaptive,2000,2800,40,0)==800 && adaptive.observe(2900,40,0,0)==900,"A failed rate waits one second");
        require(adaptive.reason()==Reason::raise,"The raise is named");
        require(run(adaptive,3000,3400,40,0)==900 && adaptive.observe(3500,40,0,0)==1000,"The next level follows six clean samples later");
        require(adaptive.observe(3600,40,0,45)==1000 && adaptive.observe(3700,40,0,45)==900 && adaptive.reason()==Reason::probe_failed,"Repeated backlog ends probation");
        require(run(adaptive,3800,5600,40,0)==900,"A level that failed again waits a doubled delay");
        require(adaptive.observe(5700,40,0,0)==1000,"The level is tried again after its delay");
        constexpr double near_limit=LHDC_USER_QUEUE_MS-20;
        lhdc::BitrateControl trimmed({48000,24,1000},true,0,665);
        trimmed.observe(100,20,0,0);
        trimmed.observe(180,195,0,10);
        require(trimmed.observe(200,25,49248,155)==500 && trimmed.reason()==Reason::loss,"A trim cannot hide transport pressure");
        lhdc::BitrateControl early({48000,24,1000},true,0,665);
        early.observe(100,20,0,0);
        require(early.before_packet(150,20,0,90,true)==1000,"Pending age alone must not force a change");
        require(early.before_packet(155,52,0,90,true)==500,"Near-full window must react before submission");
        require(fixed.before_packet(2000,185,12000,190,true)==1000,"Preflight respects fixed bitrate");
        lhdc::BitrateControl peak({48000,24,1000},true,0,665);
        peak.observe(100,20,0,0);
        peak.observe(165,85,0,15);
        require(peak.observe(200,20,0,120)==500,"Keep the queue peak within a sample interval");
        peak.reset_observations(250,1200);
        require(peak.observe(350,20,1200,0)==500,"A reset must forget old loss");
        lhdc::BitrateControl blocked({48000,24,1000},true,0,665);
        blocked.observe(100,20,0,0);
        require(blocked.observe(200,50,0,133.7)==500,"A full send window and rising PCM must reduce packet rate immediately");
        require(run(blocked,300,2100,20,0)==500 && blocked.observe(2200,20,0,0)==600,"Emergency drop retains boundary backoff");
        require(run(blocked,2300,2800,20,0)==700,"Clean link can raise at the same packet rate");
        require(blocked.observe(2900,20,0,41)==700 && blocked.observe(3000,20,0,0)==700,"One short completion spike must not undo an equal-cost raise");
        require(blocked.observe(3100,20,0,50)==700 && blocked.observe(3200,20,0,50)==600,"Repeated pressure must undo a probe");
        require(blocked.observe(3300,55,0,140)==500,"Serious backlog must bypass the settling interval");
        // Reproduce the startup drop and the isolated 49.947 ms completion
        // seen at the 500 -> 600 transition on the 679-byte X4 link.
        lhdc::BitrateControl startup({48000,24,1000},true,0,665);
        startup.observe(100,20,0,0);
        require(startup.observe(200,60,0,142.929)==500,"Protect the stream during startup congestion");
        require(run(startup,300,2200,10,0.2)==600,"Retry the boundary after two seconds");
        require(startup.observe(2300,10,0,49.947)==600,"An isolated completion spike does not cancel the boundary probe");
        require(run(startup,2400,4500,15,0.2)==900 && startup.observe(4600,15,0,0.2)==1000,"Recover full quality 4.4 seconds after startup drop");
        require(run(startup,4700,13000,15,0.2)==1000,"Stay at the requested ceiling");
        require(startup.before_packet(13050,55,0,85,true)==500,"Severe congestion still takes priority after recovery");
        require(run(startup,13150,15050,15,0.2)==600,"A sustained high rate resets the packet-rate retry delay");
        lhdc::BitrateControl steady({48000,24,1000},true,0,665);
        require(run(steady,100,60000,near_limit,0)==1000 && steady.reason()==Reason::none,"A deep steady queue alone never forces a change");
        lhdc::BitrateControl plateau({48000,24,1000},true,0,665);
        plateau.observe(100,20,0,0);
        require(plateau.observe(200,near_limit,0,0)==900 && run(plateau,300,1200,near_limit,0)==900,"A single rise near capacity cannot trigger repeated emergency drops");
        require(run(plateau,1300,3100,near_limit,0)==900 && plateau.observe(3200,near_limit,0,0)==1000,"A stable high queue gets a bounded wait before recovery");
        lhdc::BitrateControl jitter({48000,24,1000},true,0,665);
        jitter.observe(100,20,0,0);
        require(jitter.observe(200,55,0,135)==500,"A growing queue with backlog must lower the rate");
        // A late completion every seventh sample coincides with four raises.
        // Each can defer the probe by one sample, never restart the entire wait.
        for (unsigned now=300;now<=5000;now+=100)
            jitter.observe(now,now%200==0?16:5,0,now%700==0?49.947:0.2);
        require(jitter.bitrate()==1000,"Normal block-size variation and isolated late completions cannot pin the rate");
        lhdc::BitrateControl growth({48000,24,1000},true);
        require(growth.observe(100,20,0,0)==1000 && growth.observe(200,50,0,0)==1000 && growth.observe(300,80,0,0)==1000,"A rising queue is watched");
        require(growth.observe(400,110,0,0)==900 && growth.reason()==(110>=LHDC_USER_QUEUE_MS-30?Reason::overflow:Reason::queue_growth),"A queue that keeps rising lowers one level");
        lhdc::BitrateControl loss({48000,24,1000},true);
        require(loss.observe(100,40,1,0)==900 && loss.reason()==Reason::loss,"New PCM loss lowers one level");
        require(run(loss,200,1000,40,0,1)==900 && loss.observe(1100,40,1,0)==1000,"Only new PCM loss postpones recovery");
        lhdc::BitrateControl repeated({48000,24,1000},true,0,665);
        require(repeated.observe(100,30,1,0)==900 && repeated.observe(200,30,2,0)==500,"Fresh losses during settling reach the cheaper packet rate");
        lhdc::BitrateControl overflow({48000,24,1000},true,0,665);
        require(overflow.observe(100,near_limit,0,50)==900 && overflow.reason()==Reason::overflow,"Backlog near capacity lowers one level");
        require(overflow.observe(200,near_limit,0,50)==500,"Imminent overflow does not wait for the step to settle");
        // The field log of r23: with the 665 byte payload of a 679 byte media
        // MTU, 400 and 500 kbps pack two frames per packet and 600 kbps and
        // above only one, so the link carried 500 while 700 overflowed. The
        // ladder then sat at 400 for five minutes with no send backlog because
        // the PCM queue a stall left behind stayed at 150 ms.
        lhdc::BitrateControl tiers({48000,24,1000},true,0,665);
        require(tiers.observe(100,40,0,0)==1000 && tiers.observe(200,40,0,50)==1000 && tiers.observe(300,40,0,50)==1000,"Short backlog keeps the chosen rate");
        require(tiers.observe(400,40,0,50)==900,"A congestion event costs one step");
        require(run(tiers,500,1200,40,50)==900,"The step settles first");
        require(tiers.observe(1300,40,0,50)==500,"Congestion that goes on goes straight to the highest rate that sends fewer packets");
        require(run(tiers,1400,3900,40,50)==500,"A level with no cheaper level below gives way only to repeated failures");
        require(tiers.observe(4000,40,0,50)==400,"The third close failure opens the protocol floor");
        require(run(tiers,4100,4900,70,0)==400 && tiers.observe(5000,70,0,0)==500,"A deep steady queue still permits a raise after backoff");
        require(run(tiers,5100,6100,30,0)==500 && tiers.observe(6200,30,0,0)==600,"Confirm stability before doubling packet rate");
        require(tiers.observe(6300,30,0,45)==600 && tiers.observe(6400,30,0,45)==500,"Two slow windows roll back the probe");
        require(run(tiers,6500,10300,30,0)==500 && tiers.observe(10400,30,0,0)==600,"Repeated packet-rate failure doubles the backoff");
        require(run(tiers,10500,10900,30,0)==600 && tiers.observe(11000,30,0,0)==700,"Equal packet rates climb after 600 ms");
        require(run(tiers,11100,12700,30,0)==900 && tiers.observe(12800,30,0,0)==1000,"The chosen rate is reachable again");
        lhdc::BitrateControl retries({48000,24,600},true,0,665);
        retries.observe(100,20,0,0);
        std::uint64_t event_ms=200;
        for (const auto delay:{2000u,4000u,8000u,12000u,12000u}) {
            require(retries.observe(event_ms,60,0,135)==500,"Congestion rolls back to two frames per packet");
            require(run(retries,event_ms+100,event_ms+delay-100,20,0)==500,"No repeated probes during cooldown");
            require(retries.observe(event_ms+delay,20,0,0)==600,"Retry delay must be capped");
            event_ms+=delay+100;
        }
        lhdc::BitrateControl fractional({44100,24,900},true);
        require(fractional.bitrate()==900 && fractional.observe(100,near_limit,0,50)==800,"44.1 kHz uses the actual encoder bitrate ladder");
        lhdc::BitrateControl low({48000,24,320},true);
        require(low.observe(1000,300,20,500)==320,"Low ceilings do not invent unsupported adaptive levels");
        require(lhdc::encoded_frame_bytes({44100,24,1000})==682,"44.1 kHz 1000 kbps needs a larger MTU");
        require(lhdc::encoded_frame_bytes({48000,24,1000})==626,"48 kHz 1000 kbps frame size");
        rejects([]{lhdc::Encoder encoder({44100,24,1000},658);},"Reject oversized frames before encoding");
        // A rate outside the encoder's own table is offered next to the table
        // entries but never enters the adaptive ladder.
        require(lhdc::bitrates(48000).size()==9,"The encoder table keeps its own entries");
        require(lhdc::selectable_bitrates(48000).size()==12,"The targeted rates are offered next to the table");
        const auto encoder_table=lhdc::bitrates(48000);
        require(std::find(encoder_table.begin(),encoder_table.end(),600u)==encoder_table.end(),"The targeted rate stays out of the encoder table");
        require(lhdc::manual_bitrate(600)&&lhdc::manual_bitrate(700)&&lhdc::manual_bitrate(800)&&!lhdc::manual_bitrate(900),"Only the targeted rates are marked as such");
        require(lhdc::encoded_frame_bytes({48000,24,600})==376,"48 kHz 600 kbps frame size");
        require(lhdc::encoded_frame_bytes({48000,24,700})==438,"48 kHz 700 kbps frame size");
        require(lhdc::encoded_frame_bytes({48000,24,800})==502,"48 kHz 800 kbps frame size");
        require(lhdc::encoded_frame_bytes({44100,24,600})==410,"44.1 kHz 600 kbps frame size");
        require(lhdc::encoded_frame_bytes({44100,24,700})==478,"44.1 kHz 700 kbps frame size");
        require(lhdc::encoded_frame_bytes({44100,24,800})==546,"44.1 kHz 800 kbps frame size");
        rejects([]{lhdc::quality_index({48000,24,600});},"A targeted rate has no table index");
        rejects([]{lhdc::quality_index({48000,24,800});},"A targeted rate has no table index");
        rejects([]{lhdc::validate_profile({48000,24,550});},"An unknown rate is rejected");
        lhdc::validate_profile({48000,24,900});
        lhdc::validate_profile({48000,24,600});
        lhdc::validate_profile({48000,24,700});
        lhdc::validate_profile({48000,24,800});
        lhdc::BitrateControl targeted({48000,24,600},false);
        require(targeted.bitrate()==600&&targeted.observe(1000,300,10000,500)==600,"A fixed targeted rate never drops");
        lhdc::BitrateControl targeted_adaptive({48000,24,600},true);
        require(targeted_adaptive.bitrate()==600,"An adaptive targeted ceiling starts at the rate the user chose");
        require(targeted_adaptive.observe(15200,60,0,0)==600,"An adaptive targeted ceiling stays at the targeted rate");
        lhdc::BitrateControl targeted_high({48000,24,800},false);
        require(targeted_high.bitrate()==800&&targeted_high.observe(1000,300,10000,500)==800,"A fixed targeted rate never drops");
        lhdc::BitrateControl targeted_steps({48000,24,800},true);
        require(targeted_steps.bitrate()==800,"An 800 kbps ceiling starts at 800");
        require(targeted_steps.observe(8100,near_limit,0,50)==700 && targeted_steps.observe(8200,near_limit,0,50)==600,"Without a known MTU the ladder holds a step between every two rates");
        lhdc::BitrateControl tier_floor({48000,24,800},true,0,665);
        require(tier_floor.observe(8100,near_limit,0,50)==700 && tier_floor.observe(8200,near_limit,0,50)==500,"An 800 kbps ceiling leaves the one-frame levels when they stay congested");
        tier_floor.observe(8250,20,0,160);
        tier_floor.reset_observations(80000,500);
        require(tier_floor.observe(80100,near_limit,500,0)==500,"Resume ignores stale pending age, queue growth and suspended losses");
        require(run(tier_floor,80200,81100,70,0,500)==500 && tier_floor.observe(81200,70,500,0)==600,"Suspended time does not count toward 1.2 clean seconds");
        const auto targeted_follow=lhdc::follow_pcm({48000,24,600},44100,24,false);
        require(targeted_follow.sample_rate==44100&&targeted_follow.kbps==600,"A targeted rate follows the PCM sample rate");
        {
            lhdc::Encoder encoder({48000,24,600},658);
            std::uint32_t frames=0;
            for (unsigned block=0;block<24;++block) {
                const auto packet=encoder.encode(av::Bytes(encoder.block_bytes()));
                if (!packet.payload.empty()) {
                    require(packet.payload.size()==376,"The targeted rate produces the expected frame length");
                    frames+=packet.frames;
                }
            }
            require(frames>0,"The targeted rate produces frames");
        }
        {
            lhdc::Encoder encoder({48000,24,800},658);
            std::uint32_t frames=0;
            for (unsigned block=0;block<24;++block) {
                const auto packet=encoder.encode(av::Bytes(encoder.block_bytes()));
                if (!packet.payload.empty()) {
                    require(packet.payload.size()==502,"The 800 kbps rate produces the expected frame length");
                    frames+=packet.frames;
                }
            }
            require(frames>0,"The 800 kbps rate produces frames");
        }
        require(av::command(0,av::Signal::discover)==av::Bytes{0,1},"Discover command bytes");
        require(av::command(15,av::Signal::get_capabilities,av::Bytes{4})==av::Bytes{0xf0,2,4},"SEID encoding");
        rejects([]{av::command(16,av::Signal::discover);},"Label range");
        av::Reassembler parser;
        auto response=parser.consume(av::unhex("020104080a08"));
        require(response && response->label==0 && response->type==av::MessageType::accept,"Accept header");
        const auto seps=av::endpoints(response->payload);
        require(seps.size()==2 && seps[0].seid==1 && seps[0].sink && !seps[0].in_use && seps[1].seid==2,"Discover endpoints");
        rejects([]{av::endpoints(av::Bytes{4});},"Odd Discover length");
        rejects([]{av::endpoints(av::Bytes{0,8});},"Zero SEID");
        rejects([]{av::endpoints(av::Bytes{4,8,4,8});},"Duplicate SEID");
        rejects([]{av::endpoints(av::Bytes{0xfc,8});},"Reserved SEID");
        require(!parser.consume(av::unhex("3603020100")),"Start fragment");
        require(!parser.consume(av::unhex("3a070d00ff3a")),"Continue fragment");
        response=parser.consume(av::unhex("3e050000354c10d4110000"));
        require(response && response->label==3 && response->payload==av::local_capabilities(),"Fragment reassembly");
        rejects([&]{parser.consume(av::Bytes{0x0e});},"Orphan end");
        rejects([&]{parser.consume(av::Bytes{0x06,1,2});},"Invalid fragment count");
        parser.consume(av::Bytes{0x06,2,2,1});
        rejects([&]{parser.consume(av::Bytes{0x1e,0});},"Mismatched transaction");
        require(parser.consume(av::Bytes{2,1}).has_value(),"Parser resets after error");
        const auto caps=av::local_capabilities();
        std::vector<av::Signal> steps;
        av::Stream stream([&](av::Signal signal,const av::Bytes& payload) {
            steps.push_back(signal);
            if (signal==av::Signal::get_configuration) return caps;
            if (signal==av::Signal::set_configuration) require(payload==av::unhex("0c040100070d00ff3a050000354c10d4110000"),"Stream source/sink configuration SEIDs");
            else require(payload==av::Bytes{12},"Stream command remote SEID");
            return av::Bytes{};
        },3,caps,caps);
        rejects([&]{stream.start();},"Start before configuration");
        stream.configure();
        require(stream.state()==av::StreamState::configured &&
            steps==std::vector<av::Signal>{av::Signal::set_configuration,av::Signal::get_configuration},
            "Prepared idle stream must verify its configuration without Open or Start");
        stream.open();
        rejects([&]{stream.start();},"Start before media L2CAP");
        stream.media_ready(); stream.start(); stream.suspend(); stream.close();
        require(steps==std::vector<av::Signal>{av::Signal::set_configuration,av::Signal::get_configuration,av::Signal::open,av::Signal::start,av::Signal::suspend,av::Signal::close},"AVDTP playback transaction order");
        require(stream.state()==av::StreamState::idle,"Normal close releases configuration");
        steps.clear();
        stream.configure(); stream.abort();
        require(stream.state()==av::StreamState::idle &&
            steps==std::vector<av::Signal>{av::Signal::set_configuration,av::Signal::get_configuration,av::Signal::abort},
            "A changed idle configuration must be releasable before any media channel opens");
        steps.clear();
        av::Stream mismatch([&](av::Signal signal,const av::Bytes&) {
            steps.push_back(signal);
            if (signal==av::Signal::get_configuration) return av::Bytes{};
            return av::Bytes{};
        },3,caps,caps);
        rejects([&]{mismatch.configure();},"Configuration readback must match before Open");
        rejects([&]{mismatch.open();},"Readback failure must not permit Open");
        mismatch.abort();
        require(steps==std::vector<av::Signal>{av::Signal::set_configuration,av::Signal::get_configuration,av::Signal::abort},"Accepted config is aborted after readback failure");
        av::Stream rejection([&](av::Signal signal,const av::Bytes&) {
            if (signal==av::Signal::get_configuration) return caps;
            if (signal==av::Signal::start) throw std::runtime_error("Captured Start reject");
            return av::Bytes{};
        },3,caps,caps);
        rejection.configure(); rejection.open(); rejection.media_ready();
        rejects([&]{rejection.start();},"Start reject stops streaming");
        require(rejection.state()==av::StreamState::opened,"Start reject cannot mark stream active");
        rejection.abort();
        const auto tlvs=av::capabilities(caps);
        const auto vendor=av::vendor_codec(tlvs[1]);
        require(tlvs.size()==2 && vendor && vendor->vendor_id==0x53a && vendor->codec_id==0x4c35 && vendor->data.size()==5,"Vendor codec endianness");
        require(av::select_configuration(caps,{})==caps,"LHDC intersection");
        // Enco X4 capture: 2026-10-04, transport-20261004-214048-850-Test.
        av::Reassembler captured;
        const auto discovered=captured.consume(av::unhex("0201040808080c08"));
        require(discovered.has_value(),"Captured Discover response");
        const auto actual_seps=av::endpoints(discovered->payload);
        require(actual_seps.size()==3 && actual_seps[2].seid==3 && actual_seps[2].sink && !actual_seps[2].in_use,"Captured LHDC sink SEP");
        const auto actual_caps=captured.consume(av::unhex("32020100070d00ff3a050000354c3016114000"));
        require(actual_caps.has_value(),"Captured GetCapabilities response");
        require(av::select_configuration(actual_caps->payload,{})==caps,"Captured peer accepts fixed format intersection");
        const auto peer=av::v5_capabilities(actual_caps->payload);
        require(peer.sample_rates==std::vector<std::uint32_t>{44100,48000} && peer.bit_depths==std::vector<std::uint32_t>{16,24},"Captured rate and depth masks");
        require(peer.min_kbps==64 && peer.max_kbps==400,"Captured bitrate bounds");
        require(av::select_configuration(actual_caps->payload,{44100,24,240})==av::unhex("0100070d00ff3a050000354c2052110000"),"44.1k S24 configuration bytes");
        rejects([&]{av::select_configuration(actual_caps->payload,{96000,16,400});},"Peer does not advertise 96k");
        rejects([&]{av::select_configuration(actual_caps->payload,{48000,24,500});},"Peer bitrate ceiling");
        rejects([]{lhdc::quality_index({44100,16,256});},"44.1k must not silently select 240 for 256");
        const auto followed=lhdc::follow_pcm({48000,24,256},44100,16,false);
        require(followed.sample_rate==44100 && followed.bits==16 && followed.kbps==240,"Follow Windows PCM and preserve the bitrate quality index");
        const auto floating=lhdc::follow_pcm({44100,16,480},192000,32,true);
        require(floating.sample_rate==192000 && floating.bits==24 && floating.kbps==500,"High rate float PCM uses 24-bit encoding without downsampling");
        rejects([]{lhdc::follow_pcm({48000,24,400},88200,24,false);},"Unsupported Windows rate must not silently resample");
        rejects([]{lhdc::follow_pcm({48000,24,400},48000,32,false);},"Unsupported integer PCM representation");
        // Synthetic full-range peer, distinct from the Enco X4 hardware capture.
        const auto full_range=av::unhex("0100070d00ff3a050000354c3506110000");
        require(av::v5_capabilities(full_range).max_kbps==1000,"Peer can advertise the 1 Mbps limit");
        for (const auto rate:{96000u,192000u}) for (const auto bits:{16u,24u})
            for (const auto kbps:{500u,900u,1000u}) {
                av::select_configuration(full_range,{rate,bits,kbps});
                lhdc::Encoder encoder({rate,bits,kbps},672-lhdc::media_header_bytes);
                lhdc::Packetizer media(672,encoder.block_samples());
                av::Bytes samples(encoder.block_bytes());
                std::uint32_t random=1; unsigned emitted=0;
                for (unsigned block=0;block<24;++block) {
                    for (auto& byte:samples) { random=random*1664525u+1013904223u; byte=static_cast<std::uint8_t>(random>>24); }
                    const auto packet=encoder.encode(samples);
                    require(media.pack(packet).size()<=672,"High rate and bitrate profiles respect actual media packet budget");
                    emitted+=packet.frames;
                }
                require(emitted>0,"High rate encoder emits media frames");
            }
        for (const auto rate:peer.sample_rates) for (const auto bits:peer.bit_depths)
            for (const auto kbps:lhdc::bitrates(rate)) {
                if (kbps>peer.max_kbps) continue;
                av::select_configuration(actual_caps->payload,{rate,bits,kbps});
                lhdc::Encoder encoder({rate,bits,kbps},658);
                lhdc::Packetizer media(672,encoder.block_samples());
                std::uint32_t encoded=0;
                for (unsigned block=0;block<24;++block) {
                    const auto packet=encoder.encode(av::Bytes(encoder.block_bytes()));
                    const auto sdu=media.pack(packet);
                    require(sdu.size()<=672,"All advertised profiles respect media MTU");
                    if (!sdu.empty()) {
                        require(sdu[0]==0x80 && sdu[1]==0x60 && sdu[12]==packet.frames*4,"Media header and frame count");
                        encoded+=packet.frames;
                    }
                }
                require(encoded>0 && encoded<=24,"Profile produces actual frames");
            }
        lhdc::Packetizer wrapping(20,240,65535,0xffffff00u,255);
        {
            lhdc::Packetizer gap(665,240,99,1000,7);
            gap.skip_samples(4800);
            require(gap.pack({{0xaa},2})==av::unhex("80600063000016a8000000010807aa"),"Dropped PCM advances RTP sample time without inventing packet sequence gaps");
            require(gap.pack({{0xbb},1})==av::unhex("8060006400001888000000010408bb"),"Normal RTP time continues after a PCM gap");
            lhdc::Packetizer overflow(665,240,0,0xfffffff0u);
            overflow.skip_samples(0x100000020ull);
            require(overflow.pack({{0xcc},1})==av::unhex("8060000000000010000000010400cc"),"Large PCM gaps wrap the RTP clock without changing sequence numbers");
            lhdc::Encoder held({48000,24,500},665);
            require(held.encode(av::Bytes(held.block_bytes())).frames==0 && held.buffered_samples()==240,"A partially assembled packet retains its source sample count");
            held=lhdc::Encoder({48000,24,500},665);
            require(held.buffered_samples()==0,"A discontinuity discards pre-gap encoded samples");
        }
        require(wrapping.pack({{},0}).empty(),"Buffered empty encode has no RTP packet");
        require(wrapping.pack({{0xaa,0xbb},2})==av::unhex("8060ffffffff ff000000000108ffaabb"),"Exact RTP/LHDC bytes before rollover");
        require(wrapping.pack({{0xcc},1})==av::unhex("80600000000000e0000000010400cc"),"RTP timestamp and both sequence rollovers");
        rejects([&]{wrapping.pack({av::Bytes(7),1});},"Packetizer MTU boundary");
        rejects([&]{wrapping.pack({{1},64});},"LHDC count overflow");
        const auto configured=captured.consume(av::unhex("4203"));
        require(configured && configured->type==av::MessageType::accept && configured->signal==av::Signal::set_configuration && configured->payload.empty(),"Captured SetConfiguration Accept");
        const auto readback=captured.consume(av::unhex("52040100070d00ff3a050000354c10d4110000"));
        require(readback && readback->payload==caps,"Captured configuration readback");
        auto incompatible=caps; incompatible[12]=0x04;
        rejects([&]{av::select_configuration(incompatible,{});},"Peer missing 48k");
        incompatible=caps; incompatible[13]=0xd2;
        rejects([&]{av::select_configuration(incompatible,{});},"Peer missing S16");
        incompatible=caps; incompatible[14]=0x10;
        rejects([&]{av::select_configuration(incompatible,{});},"Peer missing version1");
        incompatible=caps; incompatible.insert(incompatible.end(),{4,2,2,0});
        require(av::select_configuration(incompatible,{})==caps,"Optional content protection is omitted rather than blocking unprotected playback");
        rejects([]{av::capabilities(av::Bytes{7,13,0});},"Truncated TLV");
        rejects([]{av::vendor_codec(av::Capability{7,{0,255}});},"Truncated vendor ID");
        rejects([]{av::unhex("012");},"Odd hex input");
        rejects([]{av::unhex("0z");},"Invalid hex input");
        require(av::unhex("00 01\nff")==av::Bytes{0,1,255},"Whitespace in hex");
        av::verify_configuration(caps,caps,caps);
        // A peer may answer GetConfiguration with its own capability table instead of the
        // configuration that was requested. The readback is a diagnostic, not a verdict:
        // only the selected configuration is checked against the advertised capabilities.
        const auto peer_table=av::unhex("0100070d00ff3a050000354c3507114000");
        require(av::verify_configuration(av::local_capabilities(lhdc::Profile{48000,24,900}),peer_table,peer_table)
            ==av::ConfigurationReadback::capability_echo,"A differing readback no longer fails the deployment");
        const auto narrow_peer=av::unhex("0100070d00ff3a050000354c3512114000");
        rejects([&]{av::verify_configuration(av::local_capabilities(lhdc::Profile{48000,24,900}),narrow_peer,narrow_peer);},
            "A selected configuration beyond the advertised range is still refused");
        lhdc::Encoder first,second;
        require(first.block_samples()==240 && first.block_bytes()==960,"PCM block dimensions");
        rejects([&]{first.encode(av::Bytes(959));},"Partial PCM input");
        rejects([]{lhdc::Encoder bad(299);},"Invalid payload MTU");
        av::Bytes pcm(first.block_bytes());
        std::uint32_t state=0x12345678;
        unsigned frames=0,packets=0,empty=0;
        for (unsigned i=0;i<100;++i) {
            for (auto& byte:pcm) {state=state*1664525u+1013904223u;byte=static_cast<std::uint8_t>(state>>24);}
            const auto a=first.encode(pcm),b=second.encode(pcm);
            require(a.payload==b.payload && a.frames==b.frames,"Independent encoder determinism");
            require(a.payload.size()<=660,"Encoder payload MTU");
            if (a.payload.empty()) {++empty;require(a.frames==0,"Empty output is not a frame");}
            else {++packets;frames+=a.frames;}
        }
        require(frames==100 && packets==50 && empty==50,"Buffered encoder output boundaries");
        lhdc::Encoder live({48000,24,1000},665);
        lhdc::Packetizer live_media(679,live.block_samples());
        av::Bytes live_pcm(live.block_bytes(),0x35);
        unsigned live_frames=0,live_packets=0;
        for (const auto kbps:{1000u,500u,900u,1000u,400u}) {
            live.set_bitrate(kbps);
            require(live.bitrate()==kbps,"Live encoder accepts the requested bitrate");
            unsigned supplied=0,emitted=0;
            while (supplied<40 || supplied!=emitted) {
                const auto packet=live.encode(live_pcm); ++supplied;
                emitted+=packet.frames;
                const auto sdu=live_media.pack(packet);
                if (sdu.empty()) {
                    rejects([&]{live.set_bitrate(900);},"Reject bitrate changes with buffered frames");
                    continue;
                }
                const auto sequence=(sdu[2]<<8)|sdu[3];
                const auto timestamp=(std::uint32_t(sdu[4])<<24)|(std::uint32_t(sdu[5])<<16)|(sdu[6]<<8)|sdu[7];
                require(sequence==live_packets++,"Live bitrate changes preserve RTP sequence");
                require(timestamp==live_frames*live.block_samples(),"Live bitrate changes preserve RTP time");
                live_frames+=packet.frames;
            }
            require(supplied==emitted,"Live bitrate change neither loses nor duplicates frames");
        }
        lhdc::Encoder limited({44100,24,400},665);
        rejects([&]{limited.set_bitrate(1000);},"Live bitrate changes enforce the media MTU");
        const auto path=std::filesystem::current_path()/"core-test-tone.wav";
        lhdc::write_test_wav(path,1);
        const auto wav=lhdc::read_wav(path);
        require(wav.sample_rate==48000 && wav.pcm.size()==192000,"WAV round trip");
        {
            std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
            file.seekp(22);file.put(1); // mono declaration contradicts stereo PCM
        }
        rejects([&]{lhdc::read_wav(path);},"Unsupported PCM format");
        std::filesystem::remove(path);
        for (const auto rate:{44100u,48000u}) {
            lhdc::write_test_wav(path,1,rate,24);
            const auto packed=lhdc::read_wav(path);
            require(packed.sample_rate==rate && packed.bits==24 && packed.pcm.size()==rate*6,"Packed S24 WAV round trip");
            std::filesystem::remove(path);
        }
        std::cout << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
