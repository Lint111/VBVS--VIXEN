#include "AppFlowBlobFile.h"

#include "Logger.h"
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <type_traits>

namespace Vixen::AppFlow {
namespace {

Logger* BlobLogger() {
#if VIXEN_LOG_OUTPUT
    static Logger logger("AppFlowBlobFile", true);
    return &logger;
#else
    return nullptr;
#endif
}

std::optional<uint32_t> Number(std::string_view token, int base = 10) {
    uint32_t value = 0;
    const char* begin = token.data();
    const char* end = token.data() + token.size();
    if (base == 16 && token.starts_with("0x")) begin += 2;
    auto result = std::from_chars(begin, end, value, base);
    if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
    return value;
}

#if VIXEN_LOG_OUTPUT
bool ReportBlobError(const std::string& message) {
    VIXEN_LOG_ERROR(BlobLogger(), "appflow: " + message);
    return false;
}
#else
#define ReportBlobError(...) false
#endif

bool ReadU32(std::istringstream& line, uint32_t& out, const char* what) {
    std::string token;
    if (!(line >> token)) return ReportBlobError(std::string("missing ") + what);
    auto parsed = Number(token);
    if (!parsed) return ReportBlobError(std::string("bad ") + what + " '" + token + "'");
    out = *parsed;
    return true;
}

bool ReadHex32(std::istringstream& line, uint32_t& out) {
    std::string token;
    if (!(line >> token) || !token.starts_with("0x")) return ReportBlobError("bad shape hash");
    auto parsed = Number(token, 16);
    if (!parsed) return ReportBlobError("bad shape hash '" + token + "'");
    out = *parsed;
    return true;
}

bool Footprint(std::string_view token, uint32_t& out) {
    if (auto parsed = Number(token)) { out = *parsed; return true; }
    constexpr std::string_view prefix = "sizeof(";
    if (token.starts_with(prefix) && token.ends_with(')')) {
        const auto type = token.substr(prefix.size(), token.size() - prefix.size() - 1);
        if (type == "LayerState") { out = sizeof(Generated::LayerState); return true; }
    }
    return ReportBlobError("bad action footprint '" + std::string(token) + "'");
}

template <typename T>
bool Narrow(uint32_t value, T& out, const char* what) {
    if (value > static_cast<uint32_t>(std::numeric_limits<std::underlying_type_t<T>>::max()))
        return ReportBlobError(std::string(what) + " is out of range");
    out = static_cast<T>(value);
    return true;
}

} // namespace

AppFlowBlobFile::AppFlowBlobFile(AppFlowBlobFile&& other) noexcept
    : strings_(std::move(other.strings_)),
      paramArrays_(std::move(other.paramArrays_)),
      actions_(std::move(other.actions_)),
      transitions_(std::move(other.transitions_)),
      states_(std::move(other.states_)),
      initialState_(other.initialState_),
      terminalStates_(std::move(other.terminalStates_)),
      elementTriggers_(std::move(other.elementTriggers_)),
      keyDefaults_(std::move(other.keyDefaults_)),
      returnEdges_(std::move(other.returnEdges_)),
      dataTargets_(std::move(other.dataTargets_)),
      shapeHash_(other.shapeHash_) {
    RebindView();
}

AppFlowBlobFile& AppFlowBlobFile::operator=(AppFlowBlobFile&& other) noexcept {
    if (this == &other) return *this;
    strings_ = std::move(other.strings_);
    paramArrays_ = std::move(other.paramArrays_);
    actions_ = std::move(other.actions_);
    transitions_ = std::move(other.transitions_);
    states_ = std::move(other.states_);
    initialState_ = other.initialState_;
    terminalStates_ = std::move(other.terminalStates_);
    elementTriggers_ = std::move(other.elementTriggers_);
    keyDefaults_ = std::move(other.keyDefaults_);
    returnEdges_ = std::move(other.returnEdges_);
    dataTargets_ = std::move(other.dataTargets_);
    shapeHash_ = other.shapeHash_;
    RebindView();
    return *this;
}

void AppFlowBlobFile::RebindView() noexcept {
    view_ = Generated::AppFlowContainerView(
        actions_, transitions_, elementTriggers_, keyDefaults_, returnEdges_, dataTargets_,
        states_, initialState_, terminalStates_);
}

std::optional<AppFlowBlobFile> AppFlowBlobFile::Parse(std::string_view text) {
    try {
        AppFlowBlobFile file;
        std::istringstream input{std::string(text)};
        std::string raw;
        bool haveModel = false;
        bool haveShape = false;
        bool haveInitial = false;
        struct ActionRow { uint32_t id; uint32_t footprint; bool hasInvert; };
        std::vector<ActionRow> actionRows;
        std::unordered_map<uint32_t, std::vector<Generated::FlowParamSchema>> paramsByAction;

        auto intern = [&](std::string value) -> const char* {
            file.strings_.push_back(std::move(value));
            return file.strings_.back().c_str();
        };

        while (std::getline(input, raw)) {
            if (raw.empty() || raw[0] == '#') continue;
            std::istringstream line(raw);
            std::string directive;
            line >> directive;
            if (directive == "model") {
                std::string model;
                if (!(line >> model) || model != "appflow") { ReportBlobError("bad model"); return std::nullopt; }
                haveModel = true;
            } else if (directive == "shape") {
                if (!ReadHex32(line, file.shapeHash_)) return std::nullopt;
                haveShape = true;
            } else if (directive == "state") {
                std::string name; uint32_t value;
                if (!(line >> name) || !ReadU32(line, value, "state id")) return std::nullopt;
                Generated::FlowStateId state;
                if (!Narrow(value, state, "state id")) return std::nullopt;
                file.states_.push_back(state);
            } else if (directive == "initial") {
                uint32_t value;
                if (haveInitial || !ReadU32(line, value, "initial state")) return std::nullopt;
                if (!Narrow(value, file.initialState_, "initial state")) return std::nullopt;
                haveInitial = true;
            } else if (directive == "terminal") {
                uint32_t value; Generated::FlowStateId state;
                if (!ReadU32(line, value, "terminal state") ||
                    !Narrow(value, state, "terminal state")) return std::nullopt;
                file.terminalStates_.push_back(state);
            } else if (directive == "guard" || directive == "action" ||
                       directive == "paramtype" || directive == "key" || directive == "mod") {
                std::string name; uint32_t value;
                if (!(line >> name) || !ReadU32(line, value, "enum value")) return std::nullopt;
            } else if (directive == "decl") {
                uint32_t id, hasInvert; std::string footprint;
                if (!ReadU32(line, id, "action id") || !(line >> footprint) ||
                    !ReadU32(line, hasInvert, "hasInvert") || hasInvert > 1) return std::nullopt;
                uint32_t bytes = 0;
                if (!Footprint(footprint, bytes)) return std::nullopt;
                actionRows.push_back({id, bytes, hasInvert != 0});
            } else if (directive == "param") {
                uint32_t action, type; std::string name;
                if (!ReadU32(line, action, "param action id") || !(line >> name) ||
                    !ReadU32(line, type, "param type")) return std::nullopt;
                Generated::FlowParamType paramType;
                if (!Narrow(type, paramType, "param type")) return std::nullopt;
                paramsByAction[action].push_back({intern(name), paramType});
            } else if (directive == "transition") {
                uint32_t from, to, guard; std::string id;
                if (!(line >> id) || !ReadU32(line, from, "transition from") || !ReadU32(line, to, "transition to") ||
                    !ReadU32(line, guard, "transition guard")) return std::nullopt;
                Generated::FlowStateId fromId, toId; Generated::FlowGuardId guardId;
                if (!Narrow(from, fromId, "transition from") || !Narrow(to, toId, "transition to") ||
                    !Narrow(guard, guardId, "transition guard")) return std::nullopt;
                file.transitions_.push_back({intern(id), fromId, toId, guardId});
            } else if (directive == "trigger") {
                uint32_t action; std::string id, element, param, on;
                if (!(line >> id >> element) || !ReadU32(line, action, "trigger action") ||
                    !(line >> param >> on)) return std::nullopt;
                if (param == "-") param.clear();
                Generated::FlowActionId actionId;
                if (!Narrow(action, actionId, "trigger action")) return std::nullopt;
                file.elementTriggers_.push_back({intern(id), intern(element), actionId, intern(param), intern(on)});
            } else if (directive == "keydefault") {
                uint32_t action, key, mods, scope, state; std::string id;
                if (!(line >> id)) return std::nullopt;
                if (!ReadU32(line, action, "key action") || !ReadU32(line, key, "key id") ||
                    !ReadU32(line, mods, "key mods") || !ReadU32(line, scope, "key scope") ||
                    !ReadU32(line, state, "key state")) return std::nullopt;
                Generated::FlowActionId actionId; Generated::KeyId keyId; Generated::KeyMod modId;
                Generated::FlowScope scopeId; Generated::FlowStateId stateId;
                if (!Narrow(action, actionId, "key action") || !Narrow(key, keyId, "key id") ||
                    !Narrow(mods, modId, "key mods") || !Narrow(scope, scopeId, "key scope") ||
                    !Narrow(state, stateId, "key state")) return std::nullopt;
                file.keyDefaults_.push_back({intern(id), actionId, {keyId, modId}, scopeId, stateId});
            } else if (directive == "return") {
                uint32_t from, key, mods; std::string id;
                if (!(line >> id)) return std::nullopt;
                if (!ReadU32(line, from, "return state") || !ReadU32(line, key, "return key") ||
                    !ReadU32(line, mods, "return mods")) return std::nullopt;
                Generated::FlowStateId fromId; Generated::KeyId keyId; Generated::KeyMod modId;
                if (!Narrow(from, fromId, "return state") || !Narrow(key, keyId, "return key") ||
                    !Narrow(mods, modId, "return mods")) return std::nullopt;
                file.returnEdges_.push_back({intern(id), fromId, {keyId, modId}});
            } else if (directive == "data") {
                uint32_t action, ordinal; std::string noun;
                if (!ReadU32(line, action, "data action") || !ReadU32(line, ordinal, "data noun ordinal") ||
                    !(line >> noun)) return std::nullopt;
                Generated::FlowActionId actionId;
                if (!Narrow(action, actionId, "data action")) return std::nullopt;
                file.dataTargets_.push_back({actionId, static_cast<ViewNounId>(ordinal)});
            } else {
                ReportBlobError("unknown directive '" + directive + "'");
                return std::nullopt;
            }
        }

        if (!haveModel || !haveShape || actionRows.empty() || file.states_.empty() || !haveInitial) {
            ReportBlobError("missing model/shape/state markers or empty action table");
            return std::nullopt;
        }
        for (const auto& row : actionRows) {
            auto it = paramsByAction.find(row.id);
            if (it == paramsByAction.end()) file.paramArrays_.emplace_back();
            else file.paramArrays_.push_back(std::move(it->second));
            const auto& params = file.paramArrays_.back();
            Generated::FlowActionId actionId;
            if (!Narrow(row.id, actionId, "action id")) return std::nullopt;
            file.actions_.push_back({actionId, row.footprint, row.hasInvert,
                                     params.empty() ? nullptr : params.data(),
                                     static_cast<uint32_t>(params.size())});
        }

        file.view_ = Generated::AppFlowContainerView(
            file.actions_, file.transitions_, file.elementTriggers_, file.keyDefaults_,
            file.returnEdges_, file.dataTargets_, file.states_, file.initialState_,
            file.terminalStates_);
        if (file.shapeHash_ != Generated::kAppFlowShapeHash) {
            ReportBlobError("shape hash mismatch: this facade change alters the interface/graph → rebuild required");
            return std::nullopt;
        }
        return file;
    } catch (const std::exception& e) {
        ReportBlobError(std::string("exception while parsing: ") + e.what());
        return std::nullopt;
    } catch (...) {
        ReportBlobError("unknown exception while parsing");
        return std::nullopt;
    }
}

std::optional<AppFlowBlobFile> AppFlowBlobFile::Load(const std::string& path) {
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) { ReportBlobError("cannot open '" + path + "'"); return std::nullopt; }
        std::ostringstream contents;
        contents << input.rdbuf();
        return Parse(contents.str());
    } catch (const std::exception& e) {
        ReportBlobError(std::string("exception while loading: ") + e.what());
        return std::nullopt;
    } catch (...) {
        ReportBlobError("unknown exception while loading");
        return std::nullopt;
    }
}

std::optional<uint32_t> AppFlowBlobFile::ReadDeclaredShapeHash(const std::string& path) {
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) return std::nullopt;

        std::string raw;
        std::optional<uint32_t> shape;
        while (std::getline(input, raw)) {
            if (raw.empty() || raw[0] == '#') continue;
            std::istringstream line(raw);
            std::string directive;
            line >> directive;
            if (directive != "shape") continue;

            std::string token;
            if (!(line >> token) || !token.starts_with("0x")) return std::nullopt;
            auto parsed = Number(token, 16);
            if (!parsed) return std::nullopt;
            shape = *parsed;
        }
        return shape;
    } catch (...) {
        return std::nullopt;
    }
}

} // namespace Vixen::AppFlow
