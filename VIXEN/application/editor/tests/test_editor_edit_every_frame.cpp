/**
 * @file test_editor_edit_every_frame.cpp
 * @brief P1-a (B8): headless in-process edit-every-frame driver for the editor.
 *
 * Boots a real EditorApplication in THIS process (VIXEN_HEADLESS=1), then for every frame sends
 * the SHIPPED AppFlow actions (SetParameter, SetNodeArgument, InsertNodeAfter/RemoveNode,
 * CreatePrimitiveLayer+Undo, SetLayerMaterial, OrbitCamera) through the editor's existing AppFlow
 * channel and ticks once. The client connects and writes before Tick(), so the channel's Poll()
 * (called from EditorApplication::Update) accepts, dispatches through AppFlowRuntime and answers in
 * the same frame: exactly one edit per frame, no round-trip wait. No new action, channel or product
 * surface is used (R764); the loopback socket is the existing endpoint.
 *
 * It is a benchmark, not a unit test: the target exists only when UNDERSET_NATIVE_BENCHMARK=ON
 * (R889) and is not registered with CTest. It skips unless VIXEN_EDIT_BENCH_DOC is set.
 *
 * Environment:
 *   VIXEN_EDIT_BENCH_DOC       document (.vxd) to open; with VIXEN_EDITOR_PACK(+_SCHEMA) a pack recipe file
 *   VIXEN_EDIT_BENCH_PLAN      param | literal-plan | mixed          (default literal-plan)
 *   VIXEN_EDIT_BENCH_SECONDS   measured run length                   (default 60)
 *   VIXEN_EDIT_BENCH_SETTLE    warm-up frames before measuring       (default 30)
 *   VIXEN_EDIT_BENCH_PLAN_LAYER   layer index of the Instance (plan) layer     (default 3)
 *   VIXEN_EDIT_BENCH_LITERAL_LAYER layer index of the literal edit            (default 0)
 *   VIXEN_EDIT_BENCH_OUT       JSON result path (optional)
 * The frame work time is the wall time of one Tick() (PreTick -> Update -> Render -> PostTick),
 * including the dispatch handled inside it. Per-pass GPU time is read from the existing
 * [GPU_SUBMIT_TIME] stdout lines by the run script.
 */
#if UNDERSET_NATIVE_BENCHMARK

#include "EditorApplication.h"
#include "EditorChannelClient.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace Vixen::Editor::Test;
using Clock = std::chrono::steady_clock;

std::string EnvOr(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

struct Step { std::string action; Json params; };

double Pct(std::vector<double> v, double q) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5))];
}

}  // namespace

TEST(EditorEditEveryFrame, RunsSixtySecondEditEveryFrameSession) {
    const std::string doc = EnvOr("VIXEN_EDIT_BENCH_DOC", "");
    if (doc.empty()) GTEST_SKIP() << "VIXEN_EDIT_BENCH_DOC not set (benchmark, not a unit test)";
    const std::string plan = EnvOr("VIXEN_EDIT_BENCH_PLAN", "literal-plan");
    const double seconds = std::atof(EnvOr("VIXEN_EDIT_BENCH_SECONDS", "60").c_str());
    const int settleFrames = std::atoi(EnvOr("VIXEN_EDIT_BENCH_SETTLE", "30").c_str());
    const int planLayer = std::atoi(EnvOr("VIXEN_EDIT_BENCH_PLAN_LAYER", "3").c_str());
    const int literalLayer = std::atoi(EnvOr("VIXEN_EDIT_BENCH_LITERAL_LAYER", "0").c_str());
    ASSERT_NE(std::getenv("VIXEN_APPFLOW_DESCRIPTOR"), nullptr) << "set VIXEN_APPFLOW_DESCRIPTOR (channel descriptor path)";

    auto app = std::make_unique<EditorApplication>(doc);
    if (const char* packRoot = std::getenv("VIXEN_EDITOR_PACK"); packRoot && *packRoot) {
        const char* schema = std::getenv("VIXEN_EDITOR_PACK_SCHEMA");
        ASSERT_NE(schema, nullptr);
        ASSERT_TRUE(app->ConfigurePack(packRoot, schema)) << app->LastEditorError();
    }
    ASSERT_TRUE(app->LoadDocument(doc)) << app->LastEditorError();

    const auto prepareStart = Clock::now();
    app->Initialize();
    app->Prepare();
    ASSERT_TRUE(app->IsPrepared()) << app->GetLastError();
    const double prepareMs = std::chrono::duration<double, std::milli>(Clock::now() - prepareStart).count();

    // The channel starts lazily on the first Update(); tick until its descriptor exists.
    ChannelClient client;
    bool open = false;
    for (int i = 0; i < 200 && !open; ++i) {
        ASSERT_EQ(app->Tick(), TickStatus::Running);
        open = client.Open(std::getenv("VIXEN_APPFLOW_DESCRIPTOR"));
    }
    ASSERT_TRUE(open) << "editor AppFlow channel did not start";

    if (plan == "structural") {
        // Benchmark through the normal channel. Readback is answered before
        // this tick's Render, so the observed time is an upper bound.
        std::ofstream out(EnvOr("VIXEN_EDIT_BENCH_OUT", "editor.csv"));
        ASSERT_TRUE(out);
        out << "edit,action,tick,work_ms,elapsed_ms,revision,frame,program,reader_builds\n";
        int tick = 0;
        auto run = [&](int edit, const char* action, Clock::time_point start, Sock socket, Json& reply) {
            const auto before = Clock::now();
            ASSERT_EQ(app->Tick(), TickStatus::Running) << app->LastEditorError();
            const auto after = Clock::now();
            uint64_t revision = 0, frame = 0;
            if (socket != kBadSock) {
                reply = client.Receive(socket);
                ASSERT_TRUE(reply.contains("result")) << reply.dump();
                if (reply.at("result").contains("editor")) {
                    const auto& state = reply.at("result").at("editor");
                    revision = state.at("previewRevisionRequested").get<uint64_t>();
                    if (revision == state.at("previewRevisionPresented").get<uint64_t>() &&
                        revision == state.at("documentRevision").get<uint64_t>())
                        frame = state.at("previewRevisionFrame").get<uint64_t>();
                }
            }
            out << edit << ',' << action << ',' << tick++ << ','
                << std::chrono::duration<double,std::milli>(after-before).count() << ','
                << std::chrono::duration<double,std::milli>(Clock::now()-start).count() << ','
                << revision << ',' << frame << ',' << app->RecipeProgramVersion() << ','
                << app->RecipeShaderBuildCount() << '\n';
        };
        Json reply;
        for (int i = 0; i < settleFrames; ++i)
            ASSERT_NO_FATAL_FAILURE(run(-1,"warm",Clock::now(),kBadSock,reply));
        auto read = client.Send("appflow.read", Json::object());
        ASSERT_NE(read, kBadSock);
        ASSERT_NO_FATAL_FAILURE(run(-1,"initial",Clock::now(),read,reply));
        auto previous = reply.at("result").at("editor").at("documentRevision").get<uint64_t>();
        // An enabled-layer change removes an entire branch of the field.
        // A subsequent numerical edit changes a single primitive in place.
        const std::vector<Step> steps{
            {"ToggleLayer", {{"layerIndex",4}}},
            {"SetNodeArgument", {{"layerIndex",0},{"node",1},{"field","halfExtents"},
                                 {"x",3.1},{"y",1.6},{"z",1.4},{"w",0.0}}},
            {"Undo", Json::object()}, {"Undo", Json::object()}
        };
        int edit = 0;
        for (const auto& step : steps) {
            const auto start = Clock::now();
            const auto serial = app->RecipeEditSerial();
            std::printf("[EDITOR_EDIT] begin=%d action=%s\n",edit,step.action.c_str());
            auto sent = client.Send("appflow.dispatch", {{"actionId",step.action},{"params",step.params}});
            ASSERT_NE(sent,kBadSock);
            ASSERT_NO_FATAL_FAILURE(run(edit,step.action.c_str(),start,sent,reply));
            ASSERT_EQ(reply.at("result").at("dispatchResult").at("name"),"Ok") << reply.dump();
            for (;;) {
                const auto requested = app->RecipeEditSerial();
                if (requested > serial && app->RecipePreviewSerial() >= requested) {
                    ASSERT_TRUE(app->RecipePreviewSucceeded(requested)) << app->LastEditorError();
                }
                auto query = client.Send("appflow.read", Json::object());
                ASSERT_NE(query,kBadSock);
                ASSERT_NO_FATAL_FAILURE(run(edit,"await",start,query,reply));
                const auto& state = reply.at("result").at("editor");
                const auto revision = state.at("documentRevision").get<uint64_t>();
                if (revision <= previous || revision != state.at("previewRevisionRequested").get<uint64_t>() ||
                    revision != state.at("previewRevisionPresented").get<uint64_t>()) continue;
                ASSERT_GT(app->RecipeEditSerial(),serial);
                ASSERT_GE(app->RecipePreviewSerial(),app->RecipeEditSerial());
                ASSERT_TRUE(app->RecipePreviewSucceeded(app->RecipeEditSerial()));
                ASSERT_GT(state.at("previewRevisionFrame").get<uint64_t>(),0u);
                previous = revision;
                break;
            }
            std::printf("[EDITOR_EDIT] visible=%d serial=%llu\n",edit,(unsigned long long)app->RecipeEditSerial());
            out.flush();
            for (int i = 0; i < (edit == 0 ? 360 : 40); ++i)
                ASSERT_NO_FATAL_FAILURE(run(edit,"hold",start,kBadSock,reply));
            ++edit;
        }
        app->DeInitialize();
        return;
    }

    // Per-frame edit script: one edit per frame, cycling; an OrbitCamera is sent every frame too.
    std::vector<Step> script;
    uint64_t frameNo = 0;
    auto nextEdits = [&](uint64_t i) {
        std::vector<Step> out;
        const double wobble = static_cast<double>(i % 200);
        if (plan == "param") {
            out.push_back({"SetParameter", {{"parameterIndex", 0}, {"value", 1.0 + (i % 40) * 0.01}}});
        } else if (plan == "literal-plan") {
            if (i % 2 == 0)
                out.push_back({"SetNodeArgument", {{"layerIndex", literalLayer}, {"node", 0}, {"field", "halfExtents"},
                                                    {"x", 2.0 + wobble * 0.002}, {"y", 0.35}, {"z", 1.25}, {"w", 0.0}}});
            else
                out.push_back({"SetNodeArgument", {{"layerIndex", planLayer}, {"node", 0}, {"field", "size"},
                                                    {"x", 1.0 + (i % 30) * 0.01}, {"y", 0.0}, {"z", 0.0}, {"w", 0.0}}});
        } else {  // mixed: every shipped edit class, one per frame
            switch (i % 8) {
                case 0: out.push_back({"SetNodeArgument", {{"layerIndex", literalLayer}, {"node", 0}, {"field", "halfExtents"},
                                                           {"x", 2.0 + wobble * 0.002}, {"y", 0.35}, {"z", 1.25}, {"w", 0.0}}}); break;
                case 1: out.push_back({"InsertNodeAfter", {{"layerIndex", literalLayer}, {"afterNode", 0}, {"op", "Round"}}}); break;
                case 2: out.push_back({"RemoveNode", {{"layerIndex", literalLayer}, {"node", 1}}}); break;
                case 3: out.push_back({"CreatePrimitiveLayer", {{"primitive", "Sphere"}}}); break;
                case 4: out.push_back({"Undo", Json::object()}); break;
                case 5: out.push_back({"SetLayerMaterial", {{"layer", 0}, {"material", (i / 8) % 2 ? "core:emissive_trim" : "core:hull_metal_major"}}}); break;
                case 6: out.push_back({"SetNodeArgument", {{"layerIndex", planLayer}, {"node", 0}, {"field", "size"},
                                                           {"x", 1.0 + (i % 30) * 0.01}, {"y", 0.0}, {"z", 0.0}, {"w", 0.0}}}); break;
                default: out.push_back({"SetParameter", {{"parameterIndex", 0}, {"value", 1.0 + (i % 40) * 0.01}}}); break;
            }
        }
        out.push_back({"OrbitCamera", {{"dYaw", 0.01}, {"dPitch", 0.0}}});
        return out;
    };

    std::vector<double> frameMs;
    std::vector<std::string> resultNames;
    uint64_t ok = 0, rejected = 0, errors = 0;
    Clock::time_point measuredStart{};
    bool measuring = false;
    for (;;) {
        const auto edits = nextEdits(frameNo);
        std::vector<Sock> pending;
        for (const auto& e : edits) {
            Json p{{"actionId", e.action}, {"params", e.params}};
            const Sock s = client.Send("appflow.dispatch", p);
            if (s != kBadSock) pending.push_back(s);
        }
        const auto t0 = Clock::now();
        const auto status = app->Tick();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        ASSERT_EQ(status, TickStatus::Running);
        for (size_t i = 0; i < pending.size(); ++i) {
            const Json r = client.Receive(pending[i]);
            const bool isEdit = i + 1 < pending.size();
            if (!isEdit || r.is_discarded() || !r.value("ok", false)) { if (isEdit) ++errors; continue; }
            const std::string name = r["result"]["dispatchResult"].value("name", "?");
            if (name == "Ok") ++ok; else ++rejected;
        }
        ++frameNo;
        if (!measuring && frameNo >= static_cast<uint64_t>(settleFrames)) {
            measuring = true;
            measuredStart = Clock::now();
        }
        if (measuring) {
            frameMs.push_back(ms);
            if (std::chrono::duration<double>(Clock::now() - measuredStart).count() >= seconds) break;
        }
    }

    const double sum = [&] { double s = 0; for (double v : frameMs) s += v; return s; }();
    size_t over20 = 0, over333 = 0, over100 = 0;
    for (double v : frameMs) { over20 += v > 20.0; over333 += v > 33.3; over100 += v > 100.0; }
    Json result{
        {"doc", doc}, {"plan", plan}, {"seconds", seconds}, {"prepare_ms", prepareMs},
        {"frames", frameMs.size()}, {"edits_ok", ok}, {"edits_rejected", rejected}, {"edit_errors", errors},
        {"frame_ms", {{"p50", Pct(frameMs, 0.50)}, {"p95", Pct(frameMs, 0.95)}, {"p99", Pct(frameMs, 0.99)},
                      {"worst", Pct(frameMs, 1.0)}, {"mean", frameMs.empty() ? 0.0 : sum / static_cast<double>(frameMs.size())}}},
        {"over_20ms", over20}, {"over_33_3ms", over333}, {"over_100ms", over100}};
    std::printf("[EDIT_EVERY_FRAME] %s\n", result.dump().c_str());
    std::fflush(stdout);
    if (const char* out = std::getenv("VIXEN_EDIT_BENCH_OUT"); out && *out) {
        std::ofstream(out) << result.dump(2) << "\n";
    }
    EXPECT_GT(ok, 0u) << "no edit was accepted; the plan indices do not fit this document";
    app->DeInitialize();
}

#endif  // UNDERSET_NATIVE_BENCHMARK
