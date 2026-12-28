#pragma once
// Test-side client of the editor's AppFlow channel (one JSON-line request per connection, the channel's wire
// contract). A test owns the frame loop: Send() before Tick(), then Receive(), so the editor answers in that frame.
#include <nlohmann/json.hpp>

#include <cstdint>
#include <fstream>
#include <string>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <sys/select.h>
#  include <unistd.h>
#endif

namespace Vixen::Editor::Test {

using Json = nlohmann::json;

#if defined(_WIN32)
using Sock = SOCKET;
constexpr Sock kBadSock = INVALID_SOCKET;
inline void CloseSock(Sock s) { closesocket(s); }
#else
using Sock = int;
constexpr Sock kBadSock = -1;
inline void CloseSock(Sock s) { ::close(s); }
#endif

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
        char part[65536];
        while (line.empty() || line.back() != '\n') {
            const auto got = ::recv(s, part, sizeof(part), 0);
            if (got <= 0) break;
            line.append(part, static_cast<size_t>(got));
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

}  // namespace Vixen::Editor::Test
