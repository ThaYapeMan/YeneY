#pragma once
#include <functional>
#include <cstdint>
#include <string>
#include <vector>
#include <utility>
#include <cctype>

namespace upnp {
using RequestHeaders = std::vector<std::pair<std::string, std::string>>;
inline std::string streamHeaderLog(const RequestHeaders& headers) {
    std::string result;
    for (const auto& header : headers) {
        std::string name = header.first;
        for (auto& c : name) c = std::tolower(static_cast<unsigned char>(c));
        if (name != "user-agent" && name != "range" && name != "icy-metadata" && name != "connection"
            && name.compare(0, 2, "x-") != 0 && name.find("sonos") == std::string::npos) continue;
        auto value = header.second.substr(0, 80);
        // Keep arbitrary client input on one journal line.
        for (auto& c : value) if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
        if (!result.empty()) result += "; ";
        result += header.first + "=" + value;
    }
    return result.empty() ? "(none)" : result;
}

class StreamRequest {
public:
    enum class Method { Get, Head, Other };
    virtual ~StreamRequest() = default;
    virtual std::string path() const = 0;
    virtual Method method() const = 0;
    virtual std::string parameter(const std::string& name) const = 0;
    virtual RequestHeaders headers() const { return {}; }
    virtual std::string peerAddress() const { return {}; }
    std::string header(std::string name) const {
        for (auto& c : name) c = std::tolower(static_cast<unsigned char>(c));
        for (auto h : headers()) {
            for (auto& c : h.first) c = std::tolower(static_cast<unsigned char>(c));
            if (h.first == name) return h.second;
        }
        return {};
    }
    virtual int64_t connectionBacklog() const { return -1; }
    virtual uint64_t connectionSentBytes() const { return UINT64_MAX; }
    virtual std::string connectionDiagnostics() const { return "tcp=unavailable end=unknown"; }
    virtual bool send(const char* data, size_t size) = 0;
    virtual bool peerClosed() = 0;
    virtual void sendTimeout(unsigned milliseconds) = 0;
    virtual void disconnect() = 0;
    virtual void reply(unsigned status, const std::string& contentType = {}) = 0;
    virtual bool aborted() const { return false; }
    virtual std::string serverName() const = 0;
};
inline constexpr char iconUri[] = "/images/pulseaudio.png?id=2.13.2";
struct StreamResource { std::string uri, iconUri; };
class StreamServer {
public:
    using Handler = std::function<bool(StreamRequest&)>;
    virtual ~StreamServer() = default;
    virtual StreamResource registerStream(const std::string& name, const std::string& path,
        const std::string& description, const std::string& contentType,
        const std::string& iconPath, Handler handler) = 0;
    virtual StreamResource resource(const std::string& name) = 0;
    virtual unsigned port() = 0;
};
}
