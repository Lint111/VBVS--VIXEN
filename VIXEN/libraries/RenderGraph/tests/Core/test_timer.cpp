/**
 * @file test_timer.cpp
 * @brief Comprehensive tests for Timer class
 *
 * Coverage: Timer.h (Target: 90%+)
 *
 * Tests:
 * - Construction and initialization
 * - Delta time measurement
 * - Elapsed time measurement
 * - Reset functionality
 * - Precision validation (microsecond+)
 * - Independence of GetElapsedTime() from delta measurement
 */

#include <gtest/gtest.h>
#include "Core/Timer.h"
#include <thread>
#include <chrono>
#include <memory>
#include <type_traits>

using namespace Vixen::RenderGraph;

class TimerTest : public ::testing::Test {
protected:
    void SetUp() override {
        timer = std::make_unique<Timer>();
    }

    void TearDown() override {
        timer.reset();
    }

    std::unique_ptr<Timer> timer;

    // Helper: Sleep for specified milliseconds
    void SleepMs(int milliseconds) {
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    }

    // The timer reads its clock somewhere inside a call, so a second reading before and after the call encloses it.
    // A loaded machine makes the sleeps longer, but never moves the timer's result out of these bounds.
    using Clock = std::chrono::high_resolution_clock;   // the timer's own clock
    struct Call {
        Clock::time_point before, after;
        double value = 0.0;
    };

    template <class Function>
    static Call Observe(const Function& function) {
        Call call;
        call.before = Clock::now();
        if constexpr (std::is_void_v<decltype(function())>) function();
        else call.value = function();
        call.after = Clock::now();
        return call;
    }
    Call Reset() { return Observe([this] { timer->Reset(); }); }
    Call Delta() { return Observe([this] { return timer->GetDeltaTime(); }); }
    Call Elapsed() { return Observe([this] { return timer->GetElapsedTime(); }); }

    // `end` returned the time since the clock reading inside `start`.
    static void ExpectMeasures(const Call& start, const Call& end) {
        const auto seconds = [](Clock::duration duration) { return std::chrono::duration<double>(duration).count(); };
        EXPECT_GE(end.value, seconds(end.before - start.after));
        EXPECT_LE(end.value, seconds(end.after - start.before));
    }
};

// ============================================================================
// Construction & Initialization
// ============================================================================

TEST_F(TimerTest, ConstructorInitializesTimer) {
    // Timer should be constructed without errors
    EXPECT_NO_THROW({
        Timer t;
    });
}

TEST_F(TimerTest, FirstDeltaTimeIsSmall) {
    const Call construction = Observe([this] { timer = std::make_unique<Timer>(); });
    ExpectMeasures(construction, Delta());
}

TEST_F(TimerTest, FirstElapsedTimeIsSmall) {
    const Call construction = Observe([this] { timer = std::make_unique<Timer>(); });
    ExpectMeasures(construction, Elapsed());
}

// ============================================================================
// Delta Time Measurement
// ============================================================================

TEST_F(TimerTest, GetDeltaTimeMeasuresTimeBetweenCalls) {
    const Call reset = Reset();
    const Call first = Delta();
    ExpectMeasures(reset, first);
    SleepMs(5);
    const Call second = Delta();
    ExpectMeasures(first, second);
    SleepMs(10);
    ExpectMeasures(second, Delta());
}

TEST_F(TimerTest, DeltaTimeIsAlwaysPositive) {
    for (int i = 0; i < 10; ++i) {
        SleepMs(1);  // Small sleep to ensure time passes
        double dt = timer->GetDeltaTime();
        EXPECT_GT(dt, 0.0) << "Iteration " << i << ": Delta time should be positive";
    }
}

TEST_F(TimerTest, ConsecutiveDeltaTimesAreIndependent) {
    // Each GetDeltaTime() call measures from the last call, not from construction or Reset().
    Reset();
    const Call first = Delta();
    SleepMs(5);
    const Call second = Delta();
    SleepMs(5);
    ExpectMeasures(first, second);
    ExpectMeasures(second, Delta());
}

TEST_F(TimerTest, DeltaTimePrecision) {
    // Sub-millisecond spans are measured too.
    Call last = Delta();
    for (int i = 0; i < 100; ++i) {
        const Call next = Delta();
        ExpectMeasures(last, next);
        last = next;
    }
}

// ============================================================================
// Elapsed Time Measurement
// ============================================================================

TEST_F(TimerTest, GetElapsedTimeIsMonotonicallyIncreasing) {
    timer->Reset();

    double elapsed1 = timer->GetElapsedTime();
    SleepMs(10);
    double elapsed2 = timer->GetElapsedTime();
    SleepMs(10);
    double elapsed3 = timer->GetElapsedTime();

    EXPECT_GT(elapsed2, elapsed1) << "Elapsed time should increase";
    EXPECT_GT(elapsed3, elapsed2) << "Elapsed time should keep increasing";
}

TEST_F(TimerTest, GetElapsedTimeMeasuresFromConstruction) {
    const Call construction = Observe([this] { timer = std::make_unique<Timer>(); });
    SleepMs(5);
    ExpectMeasures(construction, Elapsed());
}

TEST_F(TimerTest, GetElapsedTimeAccumulatesAcrossMultipleCalls) {
    const Call reset = Reset();
    SleepMs(5);
    ExpectMeasures(reset, Elapsed());
    SleepMs(5);
    ExpectMeasures(reset, Elapsed());
}

TEST_F(TimerTest, GetElapsedTimeDoesNotAffectDeltaMeasurement) {
    const Call delta = Delta();
    SleepMs(5);
    for (int i = 0; i < 3; ++i) Elapsed();
    ExpectMeasures(delta, Delta());
}

// ============================================================================
// Reset Functionality
// ============================================================================

TEST_F(TimerTest, ResetResetsStartTime) {
    const Call first = Reset();
    SleepMs(5);
    ExpectMeasures(first, Elapsed());
    const Call second = Reset();
    ExpectMeasures(second, Elapsed());
}

TEST_F(TimerTest, ResetResetsDeltaTime) {
    Delta();
    SleepMs(5);
    const Call reset = Reset();
    ExpectMeasures(reset, Delta());
}

TEST_F(TimerTest, ResetDoesNotThrow) {
    EXPECT_NO_THROW({
        timer->Reset();
        timer->Reset();
        timer->Reset();
    });
}

TEST_F(TimerTest, MultipleResetsWork) {
    for (int i = 0; i < 5; ++i) {
        const Call reset = Reset();
        SleepMs(2);
        ExpectMeasures(reset, Elapsed());
    }
}

// ============================================================================
// Edge Cases & Stress Tests
// ============================================================================

TEST_F(TimerTest, RapidGetDeltaTimeCalls) {
    // Calling GetDeltaTime() very rapidly should not crash
    timer->Reset();
    timer->GetDeltaTime();

    for (int i = 0; i < 1000; ++i) {
        double dt = timer->GetDeltaTime();
        EXPECT_GE(dt, 0.0);
    }
}

TEST_F(TimerTest, RapidGetElapsedTimeCalls) {
    // Calling GetElapsedTime() very rapidly should not crash
    timer->Reset();

    double lastElapsed = 0.0;
    for (int i = 0; i < 1000; ++i) {
        double elapsed = timer->GetElapsedTime();
        EXPECT_GE(elapsed, lastElapsed) << "Elapsed time should never decrease";
        lastElapsed = elapsed;
    }
}

TEST_F(TimerTest, LongRunningTimer) {
    const Call reset = Reset();
    SleepMs(200);
    ExpectMeasures(reset, Elapsed());
}

TEST_F(TimerTest, MultipleTimersAreIndependent) {
    // Multiple Timer instances should not interfere with each other
    Timer timer1;
    Timer timer2;

    timer1.Reset();
    SleepMs(20);
    timer2.Reset();
    SleepMs(20);

    double elapsed1 = timer1.GetElapsedTime();
    double elapsed2 = timer2.GetElapsedTime();

    // OS sleep overshoots its nominal duration (Windows scheduler ~15.6ms tick), so assert the
    // Timer's CONTRACT — independent timers, each measuring at least its sleep(s), with timer1
    // (two sleeps) clearly longer than timer2 (one) — rather than exact wall-clock values.
    EXPECT_GE(elapsed1, 0.035)
        << "Timer1 (two ~20ms sleeps), got " << (elapsed1 * 1000.0) << "ms";
    EXPECT_GE(elapsed2, 0.015)
        << "Timer2 (one ~20ms sleep), got " << (elapsed2 * 1000.0) << "ms";
    EXPECT_GT(elapsed1, elapsed2)
        << "independent timers: timer1 spans both sleeps, must exceed timer2";
}

// ============================================================================
// Usage Pattern Tests (Real-world scenarios)
// ============================================================================

TEST_F(TimerTest, GameLoopSimulation) {
    const Call reset = Reset();
    Call frame = Delta();
    ExpectMeasures(reset, frame);
    double sum = frame.value;
    for (const int milliseconds : {4, 8, 4}) {
        SleepMs(milliseconds);
        const Call next = Delta();
        ExpectMeasures(frame, next);
        sum += next.value;
        frame = next;
    }
    // The frames fill the time since Reset() without a gap, up to the rounding of the sum.
    EXPECT_GE(Elapsed().value, sum - 1e-9);
}

TEST_F(TimerTest, ProfilingUsagePattern) {
    const Call start = Reset();
    SleepMs(5);
    ExpectMeasures(start, Elapsed());
}

// ============================================================================
// Performance Characteristics
// ============================================================================

TEST_F(TimerTest, GetDeltaTimeIsLowOverhead) {
    // GetDeltaTime() should execute very quickly (< 1us typically)
    timer->Reset();

    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < 10000; ++i) {
        timer->GetDeltaTime();
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> duration = end - start;

    // 10,000 calls should take less than 10ms total (1us per call)
    EXPECT_LT(duration.count(), 0.010)
        << "10,000 GetDeltaTime() calls took " << (duration.count() * 1000.0) << "ms";
}

TEST_F(TimerTest, GetElapsedTimeIsLowOverhead) {
    // GetElapsedTime() should execute very quickly
    timer->Reset();

    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < 10000; ++i) {
        timer->GetElapsedTime();
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> duration = end - start;

    // 10,000 calls should take less than 10ms total
    EXPECT_LT(duration.count(), 0.010)
        << "10,000 GetElapsedTime() calls took " << (duration.count() * 1000.0) << "ms";
}

// ============================================================================
// Main
// ============================================================================

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
