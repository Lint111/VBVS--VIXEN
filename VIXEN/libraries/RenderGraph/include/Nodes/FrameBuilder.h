#pragma once
#include "LockCensus.h"
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace Vixen::RenderGraph::RecipeJit {
// Single producer, single consumer. An update replaces queued input.
// A slow or failed build never replaces the last published frame.
template<class Result>
class FrameBuilder {
    struct Job {
        uint64_t serial;
        std::function<Result()> build;
        std::unique_ptr<Result> result;
        std::exception_ptr failure;
    };
    Vixen::LockCensus::AtomicGate gate;
    std::condition_variable_any wake;
    std::unique_ptr<Job> queued, completed;
    uint64_t latest=0;
    bool stopping=false;
    std::condition_variable_any ready;
    std::thread worker;

    void run() {
        for (;;) {
            std::unique_ptr<Job> job;
            {
                Vixen::LockCensus::AtomicGateGuard guard(gate);
                wake.wait(gate,[this]{return stopping || queued;});
                if (stopping) return;
                job=std::move(queued);
            }
            try { job->result=std::make_unique<Result>(job->build()); }
            catch (...) { job->failure=std::current_exception(); }
            job->build={};
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            if (job->serial==latest) {
                completed.swap(job);
                ready.notify_one();
            }
        }
    }
public:
    FrameBuilder():worker([this]{run();}) {}
    ~FrameBuilder() { stop(); }

    void stop() {
        if (!worker.joinable()) return;
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            stopping=true;
        }
        wake.notify_one();
        worker.join();
        queued.reset();
        completed.reset();
    }

    void submit(uint64_t serial,std::function<Result()> build) {
        if (!worker.joinable()) {
            stopping = false;
            latest = 0;
            worker = std::thread([this]{ run(); });
        }
        auto job=std::make_unique<Job>(Job{serial,std::move(build),{},{}});
        std::unique_ptr<Job> old;
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            if (serial<=latest) return;
            latest=serial;
            old=std::move(completed);
            queued.swap(job);
        }
        wake.notify_one();
    }

    // Only capture and tests wait. Interactive frames leave immediately
    // when the requested generation is still being prepared.
    std::unique_ptr<Result> take(uint64_t serial, bool wait, std::exception_ptr& error) {
        error = {};
        std::unique_ptr<Job> job;
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            if (wait) ready.wait(gate,[&]{ return latest != serial || completed; });
            if (!completed || completed->serial!=serial) return {};
            completed.swap(job);
        }
        error = job->failure;
        return std::move(job->result);
    }
};
}
