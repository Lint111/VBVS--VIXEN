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
            if (job->serial==latest) completed.swap(job);
        }
    }
public:
    FrameBuilder():worker([this]{run();}) {}
    ~FrameBuilder() {
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            stopping=true;
        }
        wake.notify_one();
        worker.join();
    }

    void submit(uint64_t serial,std::function<Result()> build) {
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

    std::unique_ptr<Result> take(uint64_t serial) {
        std::unique_ptr<Job> job;
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            if (!completed || completed->serial!=serial) return {};
            completed.swap(job);
        }
        if (job->failure) std::rethrow_exception(job->failure);
        return std::move(job->result);
    }
};
}
