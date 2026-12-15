#include "host/signalling.hpp"
#include "host/media_session.hpp"
#include "host/pacer.hpp"
#include <deque>
#include <iostream>
#include <stdexcept>
namespace av=lhdc::avdtp;
static void require(bool value,const char* message) {
    if(!value) throw std::runtime_error(message);
}
template<class F> static void rejects(F action,const char* message) {
    try { action(); } catch(const std::exception&) { return; }
    throw std::runtime_error(message);
}
// 48 kHz, 5 ms per frame. The same 96 ms budget applies before,
// during and after a transition between one and two frames per packet.
static_assert(!lhdc::media_window_full(19,19*240,48000));
static_assert(lhdc::media_window_full(20,20*240,48000));
static_assert(!lhdc::media_window_full(9,9*480,48000));
static_assert(lhdc::media_window_full(10,10*480,48000));
static_assert(lhdc::media_window_full(15,10*240+5*480,48000));
static_assert(!lhdc::media_window_full(3,5000,48000));
static_assert(lhdc::media_window_full(32,3200,48000));
using namespace std::chrono_literals;
constexpr auto origin=std::chrono::steady_clock::time_point{};
static_assert(lhdc::media_deadline(origin+5ms,origin,5ms)==origin+5ms);
static_assert(lhdc::media_deadline(origin+5ms,origin+60ms,5ms)==origin+62500us);
static_assert(lhdc::media_deadline(origin+5ms,origin+60ms,10ms)==origin+65ms);
static_assert(lhdc::queue_pace_advance(5ms,0ms,180,100,false)==250us);
static_assert(lhdc::queue_pace_advance(10ms,0ms,180,100,false)==500us);
static_assert(lhdc::queue_pace_advance(5ms,0ms,40,100,false)==0ms);
static_assert(lhdc::queue_pace_advance(5ms,2ms,180,100,false)==0ms);
static_assert(lhdc::queue_pace_advance(5ms,0ms,180,20000,false)==0ms);
static_assert(lhdc::queue_pace_advance(5ms,0ms,180,100,true)==0ms);
struct Link {
    std::deque<av::Bytes> incoming;
    std::vector<av::Bytes> outgoing;
    std::vector<DWORD> waits;
    DWORD empty_error=ERROR_TIMEOUT;
    DWORD send_error=ERROR_SUCCESS;
    lhdc::Signalling protocol() {
        return {{48000,24,500},
            [this](auto bytes) {
                if(send_error!=ERROR_SUCCESS) throw lhdc::WindowsError("Fake signal write",send_error);
                outgoing.emplace_back(bytes.begin(),bytes.end());
            },
            [this](DWORD timeout) {
                waits.push_back(timeout);
                if(incoming.empty()) throw lhdc::WindowsError("Fake signal read",empty_error);
                auto bytes=std::move(incoming.front());incoming.pop_front();return bytes;
            }};
    }
};
struct FakeSend {
    bool used=false,done=false;
    unsigned sequence=0;
    unsigned* retired=nullptr;
    lhdc::SendTiming timing() const { return {}; }
    bool completed() const { return done; }
    std::int64_t pending_age_us() const { return done?0:85000; }
    lhdc::SendTiming wait(DWORD timeout) {
        require(used && timeout==500 && sequence==*retired,"Retire exactly once in FIFO order");
        ++*retired;
        used=false;
        return {};
    }
};
static void test_send_window() {
    lhdc::SendWindow<FakeSend> window;
    std::vector<FakeSend*> slots;
    unsigned sent=0,retired=0;
    window.prepare([&]{
        auto p=std::make_unique<FakeSend>();
        p->retired=&retired;
        slots.push_back(p.get());
        return p;
    });
    auto submit=[&](FakeSend& req) {
        require(!req.used,"Reused an active request");
        req.used=true;req.done=false;req.sequence=sent++;
    };
    rejects([&]{window.send(48000,240,[](auto&){throw std::runtime_error("submission failed");});},
            "Failed submission must propagate");
    for(unsigned i=0;i<20;++i) window.send(48000,240,submit);
    slots[1]->done=true;
    require(window.pressure(48000).near_full && retired==0,"Keep oldest in-flight request");
    require(window.send(48000,240,submit).window_blocked && retired==2,"Retire completed prefix after blocking");
    for(unsigned i=0;i<10000;++i) {
        if (i%7==0) slots[retired%slots.size()]->done=true;
        window.send(48000,i%2?240:480,submit);
        require(sent-retired<=20,"Mixed window exceeded the audio budget");
    }
    window.drain();
    require(sent==retired && slots.size()==LHDC_MEDIA_SEND_WINDOW_MAX && !window.pressure(48000).near_full,
            "Pool must drain without additional allocation");
    window.clear();
}
int main() {
    try {
        test_send_window();
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::unhex("030812"),av::unhex("120a")};
            require(protocol.close_or_abort({12}).empty(),"Close rejection must recover via Abort");
            require(link.outgoing==std::vector<av::Bytes>{av::unhex("00080c"),av::unhex("100a0c")},
                "Abort must target the same endpoint with a new transaction label");
        }
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::unhex("030812"),av::unhex("130a31")};
            rejects([&]{protocol.close_or_abort({12});},"Abort rejection must fail teardown");
        }
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::unhex("030831")};
            rejects([&]{protocol.close_or_abort({12});},"Unrelated Close rejection must propagate");
            require(link.outgoing.size()==1,"Unexpected rejection must not trigger Abort");
        }
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::command(1,av::Signal::discover)};
            protocol.poll_peer(5);
            require(link.waits==std::vector<DWORD>{5},"Idle read must use its short timeout");
            require(link.outgoing==std::vector<av::Bytes>{av::unhex("12010400")},"Idle source must answer peer discovery");
            link.incoming={av::unhex("02010c08")};
            const auto endpoints=av::endpoints(protocol.accept(av::Signal::discover));
            require(endpoints.size()==1 && endpoints[0].seid==3,"Idle command must not consume the following transaction response");
            require(link.outgoing.back()==av::command(0,av::Signal::discover),"Idle replies must not advance local transaction labels");
        }
        {
            Link link;auto protocol=link.protocol();
            // Peer GetCapabilities fragmented across a short idle poll boundary.
            link.incoming={av::unhex("140202"),av::unhex("1c04")};
            protocol.poll_peer(5);
            auto expected=av::command(1,av::Signal::get_capabilities,av::local_capabilities({48000,24,500}));
            expected[0]|=2;
            require(link.outgoing==std::vector<av::Bytes>{expected},"Idle fragmented commands must be fully reassembled and answered");
            require(link.waits.size()==2 && link.waits[0]==5 && link.waits[1]>5,"A started message must finish before a configuration transaction can take over");
        }
        const DWORD timeouts[]={ERROR_TIMEOUT,ERROR_SEM_TIMEOUT};
        for(const auto error:timeouts) {
            Link link;link.empty_error=error;auto protocol=link.protocol();
            require(!protocol.poll_peer(5) && link.outgoing.empty(),"An initial empty-poll timeout must leave the session usable");
        }
        const DWORD errors[]={ERROR_DEVICE_NOT_CONNECTED,ERROR_OPERATION_ABORTED};
        for(const auto error:errors) {
            Link link;link.empty_error=error;auto protocol=link.protocol();
            bool unchanged=false;
            try { protocol.poll_peer(5); }
            catch(const lhdc::WindowsError& failure) { unchanged=failure.code==error; }
            require(unchanged,"Disconnect and cancellation must propagate instead of appearing as an empty poll");
        }
        {
            Link link;link.send_error=ERROR_TIMEOUT;auto protocol=link.protocol();
            link.incoming={av::command(1,av::Signal::discover)};
            bool failed=false;
            try { protocol.poll_peer(5); }
            catch(const lhdc::WindowsError& error) { failed=error.code==ERROR_TIMEOUT; }
            require(failed,"A failed peer acknowledgement must not be swallowed as a receive timeout");
        }
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::unhex("140202")};
            bool failed=false;
            try { protocol.poll_peer(5); }
            catch(const lhdc::WindowsError&) { throw std::runtime_error("Partial idle message was mistaken for a harmless empty poll"); }
            catch(const std::runtime_error&) { failed=true; }
            require(failed,"A partial-message timeout must invalidate the session");
        }
        {
            Link link;auto protocol=link.protocol();
            const auto selected=av::local_capabilities({48000,24,500});
            protocol.set_configuration(selected);
            link.incoming={av::command(2,av::Signal::get_configuration,av::Bytes{4}),
                av::command(3,av::Signal::discover),av::command(4,av::Signal::start,av::Bytes{4})};
            for(unsigned i=0;i<3;++i) require(protocol.poll_peer(5),"Prepared idle configuration must keep answering peer commands");
            auto readback=av::command(2,av::Signal::get_configuration,selected);readback[0]|=2;
            require(link.outgoing==std::vector<av::Bytes>{readback,av::unhex("32010600"),av::unhex("43070431")},
                "Prepared source must expose its configuration and occupied SEP without starting idle media");
            require(!protocol.peer_released(),"Readback, discovery and rejected Start must retain the prepared configuration");
        }
        for(const auto signal:{av::Signal::close,av::Signal::abort,av::Signal::suspend}) {
            Link link;auto protocol=link.protocol();
            protocol.set_configuration(av::local_capabilities({48000,24,500}));
            link.incoming={av::command(3,signal,av::Bytes{4})};
            if(signal==av::Signal::suspend) {
                require(protocol.poll_peer(5) && protocol.take_peer_suspend(),"A peer Suspend is reported, not treated as a lost stream");
                require(!protocol.take_peer_suspend(),"A peer Suspend is reported once");
            } else rejects([&]{protocol.poll_peer(5);},"Peer stop must terminate the prepared session after acknowledgement");
            auto reply=av::command(3,signal);reply[0]|=2;
            require(link.outgoing==std::vector<av::Bytes>{reply},"Peer stop must be acknowledged");
            require(protocol.peer_released()==(signal!=av::Signal::suspend),"Only Close and Abort release the peer configuration");
        }
        {
            // A headphone that plays from another source may refuse Start.
            Link link;auto protocol=link.protocol();
            link.incoming={av::unhex("03070431")};
            require(!protocol.request(av::Signal::start,av::Bytes{4}),"A refused Start is reported, not thrown");
            link.incoming={av::unhex("1207")};
            require(protocol.request(av::Signal::start,av::Bytes{4}),"An accepted Start is reported");
        }
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::unhex("0201")};
            rejects([&]{protocol.poll_peer(5);},"An unsolicited response cannot be reused as a later Accept");
        }
        {
            Link link;auto protocol=link.protocol();
            link.incoming={av::command(4,av::Signal::discover),av::unhex("0602010c"),av::unhex("0e08")};
            const auto endpoints=av::endpoints(protocol.accept(av::Signal::discover));
            require(endpoints.size()==1 && endpoints[0].seid==3,"A transaction must handle peer commands and fragmented Accepts in order");
            require(link.outgoing.size()==2 && link.outgoing[1]==av::unhex("42010400"),"Peer command during a transaction must receive a reply");
        }
        std::cout<<"Idle signalling, fragment handoff, timeout and transaction checks passed\n";
        return 0;
    } catch(const std::exception& error) { std::cerr<<error.what()<<'\n';return 1; }
}
