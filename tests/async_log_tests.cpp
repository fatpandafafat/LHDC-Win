#include "service/async_log.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <sstream>
#include <string>
#include <syncstream>
#include <thread>
#include <vector>

namespace {
// A disk whose first write blocks until the test releases it.
class SlowDisk:public std::stringbuf {
public:
    std::promise<void> writing;
    std::shared_future<void> release;
    explicit SlowDisk(std::shared_future<void> ready):release(std::move(ready)) {}
protected:
    std::streamsize xsputn(const char* text,std::streamsize count) override {
        if(!blocked_) { blocked_=true; writing.set_value(); release.wait(); }
        return std::stringbuf::xsputn(text,count);
    }
private:
    bool blocked_=false;
};
int fail(const char* message) { std::cerr<<message<<'\n'; return 1; }
}
int main() {
    // 1. Writers never wait for a stalled disk, and lines stay whole and in order.
    {
        std::promise<void> resume;
        SlowDisk disk(resume.get_future().share());
        bool nonblocking=false;
        {
            lhdc::AsyncLogBuffer async(&disk);
            std::ostream output(&async);
            output<<"first"<<std::endl;
            disk.writing.get_future().wait();
            auto producer=std::async(std::launch::async,[&] {
                for(unsigned i=0;i<200;++i) std::osyncstream(output)<<"{\"n\":"<<i<<"}"<<std::endl;
                // A line built from several inserts still arrives whole.
                output<<"par"; output<<"tial"; output<<'\n';
                output<<"unterminated";
            });
            nonblocking=producer.wait_for(std::chrono::milliseconds(500))==std::future_status::ready;
            resume.set_value();
            producer.get();
        }
        if(!nonblocking) return fail("A stalled disk blocked the writer");
        std::string expected="first\n";
        for(unsigned i=0;i<200;++i) expected+="{\"n\":"+std::to_string(i)+"}\n";
        expected+="partial\nunterminated\n";
        if(disk.str()!=expected) return fail("Lines were lost, reordered or split");
    }
    // 2. A full queue drops whole lines, counts them and reports the loss.
    {
        std::promise<void> resume;
        SlowDisk disk(resume.get_future().share());
        std::uint64_t dropped=0;
        {
            lhdc::AsyncLogBuffer async(&disk,64);
            std::ostream output(&async);
            output<<"head"<<std::endl;
            disk.writing.get_future().wait();
            for(unsigned i=0;i<100;++i) output<<"0123456789"<<std::endl;
            dropped=async.dropped_lines();
            resume.set_value();
        }
        if(dropped==0) return fail("A bounded queue accepted unbounded lines");
        const auto text=disk.str();
        if(text.find("{\"event\":\"log_dropped\",\"lines\":"+std::to_string(dropped)+"}\n")==std::string::npos)
            return fail("The dropped line count was not reported");
        if(text.find("0123456789\n")==std::string::npos) return fail("Lines that fit were not written");
    }
    // 3. Concurrent writers never interleave inside a line.
    {
        std::stringbuf disk;
        {
            lhdc::AsyncLogBuffer async(&disk);
            std::ostream output(&async);
            std::vector<std::thread> threads;
            for(int t=0;t<4;++t) threads.emplace_back([&,t] {
                for(int i=0;i<500;++i) std::osyncstream(output)<<"thread"<<t<<"-line"<<i<<"-end"<<std::endl;
            });
            for(auto& thread:threads) thread.join();
        }
        std::istringstream lines(disk.str());
        std::string line; int count=0;
        while(std::getline(lines,line)) {
            if(line.rfind("thread",0)!=0 || line.size()<4 || line.substr(line.size()-4)!="-end") return fail("A line was interleaved");
            ++count;
        }
        if(count!=2000) return fail("Concurrent lines were lost");
    }
    std::cout<<"Service log writes stay nonblocking with a stalled disk; lines stay whole, ordered and bounded\n";
}
