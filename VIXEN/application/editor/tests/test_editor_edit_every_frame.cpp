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

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

#if defined(_WIN32)
using Sock = SOCKET;
constexpr Sock kBadSock = INVALID_SOCKET;
void CloseSock(Sock s) { closesocket(s); }
#else
using Sock = int;
constexpr Sock kBadSock = -1;
void CloseSock(Sock s) { ::close(s); }
#endif

std::string EnvOr(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

// One request per connection, the editor channel's wire contract.
class ChannelClient {
public:
    bool Open(const std::string& descriptorPath) {
        std::ifstream f(descriptorPath);
        if (!f) return false;
        const Json d = Json::parse(f, nullptr, false);
        if (d.is_discarded()) return false;
        host_ = d.value("host", "127.0.0.1");
        port_ = d.value("port", 0);
        token_ = d.value("token", "");
#if defined(_WIN32)
        WSADATA w{};
        WSAStartup(MAKEWORD(2, 2), &w);
#endif
        return port_ != 0;
    }

    // Connects and writes the request without waiting for the answer.
    Sock Send(const std::string& method, const Json& params) {
        Sock s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == kBadSock) return s;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<uint16_t>(port_));
        inet_pton(AF_INET, host_.c_str(), &a.sin_addr);
        if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { CloseSock(s); return kBadSock; }
        Json req{{"id", ++n_}, {"method", method}, {"token", token_}};
        if (!params.is_null()) req["params"] = params;
        const std::string line = req.dump() + "\n";
        if (::send(s, line.data(), static_cast<int>(line.size()), 0) != static_cast<int>(line.size())) {
            CloseSock(s);
            return kBadSock;
        }
        return s;
    }

    // Reads the one-line answer and closes the connection.
    Json Receive(Sock s) {
        std::string line;
        char c = 0;
        while (::recv(s, &c, 1, 0) == 1) {
            if (c == '\n') break;
            line.push_back(c);
        }
        CloseSock(s);
        return Json::parse(line, nullptr, false);
    }

private:
    std::string host_;
    int port_ = 0;
    std::string token_;
    int64_t n_ = 0;
};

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
        ASSERT_EQ(app->Tick(), Vixen::TickStatus::Running);
        open = client.Open(std::getenv("VIXEN_APPFLOW_DESCRIPTOR"));
    }
    ASSERT_TRUE(open) << "editor AppFlow channel did not start";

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
        ASSERT_EQ(status, Vixen::TickStatus::Running);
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
