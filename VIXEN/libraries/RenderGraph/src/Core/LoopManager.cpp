#include "Core/LoopManager.h"
#include "Core/NodeLogging.h"
#include <algorithm>
#include <cmath>

namespace Vixen::RenderGraph {

LoopManager::LoopManager() {
}

uint32_t LoopManager::RegisterLoop(const LoopConfig& config) {
    uint32_t id = nextLoopID++;

    LoopState state;
    state.config = config;
    // Loop IDs are allocated once per graph and make a safe default domain identity. Explicit
    // domain IDs remain preferred when a loop must be recognized across graph rebuilds.
    if (state.config.domain.domainId == 0) {
        state.config.domain.domainId = static_cast<uint64_t>(id) + 1;
    }
    if (state.config.domain.periodFrames == 0) {
        state.config.domain.periodFrames = 1;
    }
    state.config.domain.phase %= state.config.domain.periodFrames;
    state.reference.loopID = id;
    state.reference.shouldExecuteThisFrame = false;
    state.reference.deltaTime = 0.0;
    state.reference.stepCount = 0;
    state.reference.lastExecutedFrame = 0;
    state.reference.lastExecutionTimeMs = 0.0;
    state.reference.catchupMode = config.catchupMode;
    state.reference.domain = state.config.domain;
    state.reference.stateFrameIndex = currentFrameIndex;
    state.accumulator = 0.0;

    loops[id] = state;

    return id;
}

const LoopReference* LoopManager::GetLoopReference(uint32_t loopID) {
    auto it = loops.find(loopID);
    if (it != loops.end()) {
        return &it->second.reference;
    }
    return nullptr;
}

uint32_t LoopManager::StepsDue(uint32_t loopID, double& outDt) const {
    const auto it = loops.find(loopID);
    if (it == loops.end()) {
        outDt = 0.0;
        return 0;
    }
    outDt = it->second.config.fixedTimestep;
    return it->second.reference.stepsDue;
}

void LoopManager::UpdateLoops(double frameTime) {
    // Clamp frame time (spiral of death protection + minimum delta)
    if (frameTime <= 0.0) {
        frameTime = 0.001;  // 1ms minimum
    }

    for (auto& [id, state] : loops) {
        state.reference.stateFrameIndex = currentFrameIndex;
        state.reference.stepsDue = 0;
        state.reference.droppedSeconds = 0.0;
        // Apply per-loop max catchup time
        // Defensive: ensure maxCatchupTime is sane; default to 0.25 if invalid/uninitialized
        double effectiveMaxCatchup = state.config.maxCatchupTime;
        if (!std::isfinite(effectiveMaxCatchup) || effectiveMaxCatchup <= 0.0) {
            effectiveMaxCatchup = 0.25;
        }

        if (state.config.fixedTimestep > effectiveMaxCatchup) {
            effectiveMaxCatchup = state.config.fixedTimestep;
        }

        double clampedFrameTime = frameTime;
        if (clampedFrameTime > effectiveMaxCatchup) {
            clampedFrameTime = effectiveMaxCatchup;
            state.reference.droppedSeconds = frameTime - clampedFrameTime;
#if VIXEN_DEBUG_BUILD
            // Log warning if frame time exceeded budget
            // Note: nodeLogger not available here (not a node), use conditional compilation
            // Future: Add LoopManager-specific logger
#endif
        }

        if (state.config.fixedTimestep == 0.0) {
            // Variable rate loop - always execute
            state.reference.shouldExecuteThisFrame = true;
            state.reference.deltaTime = clampedFrameTime;
            state.reference.stepsDue = 1;
            state.reference.lastExecutedFrame = currentFrameIndex;
        } else {
            // Fixed timestep accumulator
            state.accumulator += clampedFrameTime;

            switch (state.config.catchupMode) {
                case LoopCatchupMode::FireAndForget: {
                    // Execute once with accumulated time
                    if (state.accumulator >= state.config.fixedTimestep) {
                        state.reference.shouldExecuteThisFrame = true;
                        state.reference.deltaTime = state.accumulator;
                        state.reference.stepCount++;
                        state.reference.stepsDue = 1;
                        state.reference.lastExecutedFrame = currentFrameIndex;
                        state.accumulator = 0.0;
                    } else {
                        state.reference.shouldExecuteThisFrame = false;
                    }
                    break;
                }

                case LoopCatchupMode::SingleCorrectiveStep: {
                    // Execute once with fixed dt, track debt
                    if (state.accumulator >= state.config.fixedTimestep) {
                        state.reference.shouldExecuteThisFrame = true;
                        state.reference.deltaTime = state.config.fixedTimestep;
                        state.reference.stepCount++;
                        state.reference.stepsDue = 1;
                        state.reference.lastExecutedFrame = currentFrameIndex;
                        state.accumulator -= state.config.fixedTimestep;

                        // Log debt if significant
                        if (state.accumulator > state.config.fixedTimestep) {
#if VIXEN_DEBUG_BUILD
                            // Future: Log accumulated debt
#endif
                        }
                    } else {
                        state.reference.shouldExecuteThisFrame = false;
                    }
                    break;
                }

                case LoopCatchupMode::MultipleSteps:
                default: {
                    // Whole fixed steps owed by the accumulator, all of them this call (stepsDue),
                    // capped at maxStepsPerFrame. The sub-step remainder stays in the accumulator
                    // (carried to the next frame); whole steps beyond the cap are dropped and
                    // reported in droppedSeconds. No allocation, no throw (R213, R768).
                    const double dt = state.config.fixedTimestep;
                    const uint32_t cap = state.config.maxStepsPerFrame > 0 ? state.config.maxStepsPerFrame : 1u;
                    // Epsilon keeps an exact multiple (e.g. 30 x 1/30 s) from losing a step to rounding.
                    const double owed = std::floor(state.accumulator / dt + 1e-9);
                    const uint32_t steps = owed > static_cast<double>(cap) ? cap : static_cast<uint32_t>(owed);
                    state.accumulator -= static_cast<double>(steps) * dt;
                    if (owed > static_cast<double>(cap)) {
                        const double excess = (owed - static_cast<double>(cap)) * dt;
                        state.accumulator -= excess;
                        state.reference.droppedSeconds += excess;
                    }
                    if (state.accumulator < 0.0) {
                        state.accumulator = 0.0;
                    }
                    state.reference.stepsDue = steps;
                    state.reference.shouldExecuteThisFrame = steps > 0;
                    if (steps > 0) {
                        state.reference.deltaTime = dt;
                        state.reference.stepCount += steps;
                        state.reference.lastExecutedFrame = currentFrameIndex;
                    }
                    break;
                }
            }
        }
    }
}

void LoopManager::SetCurrentFrame(uint64_t frameIndex) {
    currentFrameIndex = frameIndex;
}

} // namespace Vixen::RenderGraph
