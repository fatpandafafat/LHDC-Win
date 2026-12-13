#pragma once
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <streambuf>
#include <string>
#include <thread>

namespace lhdc {
// Hands every line written to the service log to a writer thread.
//
// The service log is a file on disk. Before this buffer existed, each event
// written with std::endl reached WriteFile and a flush on the thread that
// produced it, and std::osyncstream serializes every writer of the same
// buffer behind that one write. A slow disk, an antivirus scan of the growing
// log or a concurrent writer therefore stalled the media thread right when it
// reported a timeline resync or a bitrate change, which are the moments when
// the link is already behind. Field logs show the media thread losing up to
// 130 ms inside a log write.
//
// Writers only append to memory under a short lock. Complete lines are queued
// for the writer thread; a partial line waits until its newline arrives, so
// whole lines reach the file in order. The queue is bounded: when the disk
// stalls for long enough to fill it, new lines are dropped and counted rather
// than growing memory or blocking, and the writer records how many lines it
// lost once the disk recovers.
class AsyncLogBuffer final:public std::streambuf {
public:
    explicit AsyncLogBuffer(std::streambuf* sink,std::size_t limit_bytes=1u<<20)
        :sink_(sink),limit_(limit_bytes),worker_([this]{ run(); }) {}
    ~AsyncLogBuffer() override {
        {
            std::lock_guard lock(mutex_);
            // A last line without its newline is still kept, and terminated so
            // the next writer of the file starts on a line of its own.
            if(!partial_.empty()) { partial_+='\n'; queue_line(partial_); partial_.clear(); }
            stopping_=true;
        }
        changed_.notify_one();
        worker_.join();
    }
    AsyncLogBuffer(const AsyncLogBuffer&)=delete;
    AsyncLogBuffer& operator=(const AsyncLogBuffer&)=delete;
    std::uint64_t dropped_lines() const { std::lock_guard lock(mutex_); return dropped_; }
protected:
    // No put area is ever set, so every write arrives here or in xsputn and
    // the base class state is never shared between threads.
    int_type overflow(int_type ch) override {
        if(traits_type::eq_int_type(ch,traits_type::eof())) return traits_type::not_eof(ch);
        const char value=traits_type::to_char_type(ch);
        append(&value,1);
        return ch;
    }
    std::streamsize xsputn(const char* text,std::streamsize count) override {
        if(count>0) append(text,static_cast<std::size_t>(count));
        return count;
    }
    // A flush only wakes the writer. It never waits for the disk.
    int sync() override { changed_.notify_one(); return 0; }
private:
    void append(const char* text,std::size_t count) {
        bool ready=false;
        {
            std::lock_guard lock(mutex_);
            for(std::size_t start=0;start<count;) {
                const auto* newline=static_cast<const char*>(std::memchr(text+start,'\n',count-start));
                if(!newline) { partial_.append(text+start,count-start); break; }
                const auto end=static_cast<std::size_t>(newline-text)+1;
                partial_.append(text+start,end-start);
                queue_line(partial_);
                partial_.clear();
                start=end;
                ready=true;
            }
        }
        if(ready) changed_.notify_one();
    }
    // Caller holds the lock.
    void queue_line(const std::string& line) {
        if(pending_.size()+line.size()>limit_) { ++dropped_; return; }
        pending_+=line;
    }
    void run() {
        std::string batch;
        std::uint64_t reported=0;
        for(;;) {
            std::uint64_t dropped=0;
            bool last=false;
            {
                std::unique_lock lock(mutex_);
                changed_.wait(lock,[this]{ return stopping_ || !pending_.empty(); });
                batch.swap(pending_);
                dropped=dropped_;
                last=stopping_;
            }
            if(!batch.empty()) sink_->sputn(batch.data(),static_cast<std::streamsize>(batch.size()));
            if(dropped!=reported) {
                const auto line="{\"event\":\"log_dropped\",\"lines\":"+std::to_string(dropped-reported)+"}\n";
                sink_->sputn(line.data(),static_cast<std::streamsize>(line.size()));
                reported=dropped;
            }
            sink_->pubsync();
            batch.clear();
            if(last) {
                std::lock_guard lock(mutex_);
                if(pending_.empty()) return;
            }
        }
    }
    std::streambuf* sink_;
    const std::size_t limit_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::string partial_,pending_;
    std::uint64_t dropped_=0;
    bool stopping_=false;
    std::thread worker_;
};
}
