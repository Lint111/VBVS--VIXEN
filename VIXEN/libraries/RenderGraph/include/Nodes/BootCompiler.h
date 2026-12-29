#pragma once
#include "LockCensus.h"
#include <memory>
#include <semaphore>
#include <functional>
#include <type_traits>
#include <utility>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>

namespace Vixen::RenderGraph {
// Boot dependencies must exist before the first draw. Keep their work on
// one worker. The graph thread still owns node mutation. The worker never
// accesses graph state. Live publications use FrameBuilder instead.
class BootCompiler {
    // At boot, concurrent callers share one serial compiler.
    std::binary_semaphore submit{1};
    Vixen::LockCensus::AtomicGate gate;
    std::condition_variable_any ready;
    std::function<void()> next;
    bool stopping=false;
    std::thread worker;

    BootCompiler():worker([this] {
        for (;;) {
            std::function<void()> job;
            {
                Vixen::LockCensus::AtomicGateGuard guard(gate);
                ready.wait(gate,[this]{return stopping || next;});
                if (stopping) return;
                job.swap(next);
            }
            job();
        }
    }) {}
    ~BootCompiler() {
        {
            Vixen::LockCensus::AtomicGateGuard guard(gate);
            stopping=true;
        }
        ready.notify_one();
        worker.join();
    }
    static BootCompiler& instance() {
        static BootCompiler pool;
        return pool;
    }
public:
    template<class F> static auto run(F f) -> std::invoke_result_t<F> {
        auto& pool=instance();
        if (std::this_thread::get_id()==pool.worker.get_id()) return f();
        pool.submit.acquire();
        struct Release { std::binary_semaphore& slot; ~Release() { slot.release(); } } release{pool.submit};
        auto task=std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::move(f));
        auto result=task->get_future();
        {
            Vixen::LockCensus::AtomicGateGuard guard(pool.gate);
            pool.next=[task]{(*task)();};
        }
        pool.ready.notify_one();
        return result.get();
    }
};
}
