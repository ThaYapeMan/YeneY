#include "bridge_version.h"
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include <atomic>
#include <algorithm>
#include <chrono>
#include <optional>
#include "volume_control.h"
#include "queue_uri_log.h"
#include "podcast_settings.h"
#include "queue_backup.h"
#include "converted_join.h"
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
namespace bridge {
struct ModeStatus {
    std::string requested = "stream", active = "stream", state = "active", reason = "default-stream";
    std::string path;
    std::string positionSourceReason, transportStatus;
    std::string speakerRawState, speakerQuality, speakerPlaybackError;
    std::string positionSource = "upnp", positionPrecision = "second";
    std::string positionLink = "unavailable";
    std::optional<double> positionPrecisionMs, positionLastTrustedAnswer;
    // The projected speaker position and its monotonic reference travel together.
    std::optional<uint64_t> positionMs, positionMonoMs;
    QueueBackupSetting queueBackup;
    ConvertedJoinSetting convertedJoin;
    bool owned = false;
    uint64_t occurrence = 0;
    uint64_t speakerSilentMs = 0;
    uint32_t renderedRate = 0;
    std::vector<std::string> ownedUris;
    std::string currentUri, lastFault, title;
};
// Passive snapshot registry, never a mode controller. A single room worker
// publishes queue observations and the complete diagnostic file synchronously.
class RoomStatus {
    mutable std::mutex mutex;
    ModeStatus value;

public:
    ModeStatus status() const {
        std::lock_guard<std::mutex> lock(mutex);
        return value;
    }
    void publish(ModeStatus v) {
        std::lock_guard<std::mutex> lock(mutex);
        value = std::move(v);
    }
    static std::string quote(const std::string &t) {
        std::string out = "\"";
        for (unsigned char c : t) {
            if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else {
                if (c == '"' || c == '\\') out += '\\';
                out += c >= 32 ? char(c) : '?';
            }
        }
        return out + '"';
    }
    static std::string json(const ModeStatus &v) {
        auto q = [](const std::string &t) {
            std::string out = "\"";
            for (unsigned char c : t) {
                if (c == '"' || c == '\\') out += '\\';
                out += c >= 32 ? char(c) : '?';
            }
            return out + '"';
        };
        std::ostringstream out;
        out << "{\"firmware\":" << q(firmwareVersion()) << ",\"requested\":" << q(v.requested) << ",\"active\":" << q(v.active)
            << ",\"state\":" << q(v.state) << ",\"reason\":" << q(v.reason);
        const auto &volume = roomVolumeSettings();
        out << ",\"lms_volume\":" << q(volume.speaker ? "speaker" : "off")
            << ",\"lms_volume_source\":" << q(volume.source) << ",\"volume_max\":" << volume.maximum;
        if (v.active == "queue")
            out << ",\"queue_backup\":" << (v.queueBackup.enabled ? 1 : 0)
                << ",\"queue_backup_source\":" << q(v.queueBackup.source)
                << ",\"converted_join\":" << q(v.convertedJoin.name())
                << ",\"converted_join_source\":" << q(v.convertedJoin.source);
        for (const auto &setting : roomPodcastSettings())
            out << "," << q(setting.key) << ":" << q(setting.enabled ? "yes" : "no")
                << "," << q(std::string(setting.key)+"_source") << ":" << q(setting.source);
        if (!v.path.empty())
            out << ",\"path\":" << q(v.path);
        if (v.active == "queue") {
            // Null means the current owned row has no usable millisecond fit.
            out << ",\"position_ms\":" << (v.positionMs ? std::to_string(*v.positionMs) : "null")
                << ",\"position_mono_ms\":" << (v.positionMonoMs ? std::to_string(*v.positionMonoMs) : "null");
            out << ",\"position_source\":" << q(v.positionSource)
                << ",\"position_link\":" << q(v.positionLink)
                << ",\"position_precision_ms\":";
            if (v.positionPrecisionMs) out << *v.positionPrecisionMs; else out << "null";
            out << ",\"position_trusted_answer_age_ms\":";
            if (v.positionLastTrustedAnswer) {
                const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                out << std::max(0.0, now - *v.positionLastTrustedAnswer) * 1000;
            } else out << "null";
            out
                << ",\"position_precision\":" << q(v.positionPrecision)
                << ",\"speaker_playback_state\":" << q(v.speakerRawState)
                << ",\"speaker_playback_error\":" << q(v.speakerPlaybackError)
                << ",\"speaker_quality\":" << q(v.speakerQuality)
                << ",\"position_source_reason\":" << q(v.positionSourceReason)
                << ",\"transport_status\":" << q(v.transportStatus)
                << ",\"speaker_silent_ms\":" << v.speakerSilentMs
                << ",\"occurrence\":" << v.occurrence << ",\"owned\":" << (v.owned ? "true" : "false")
                << ",\"rendered_rate\":" << v.renderedRate << ",\"current_owned_item\":" << q(queueUriLog(v.currentUri))
                << ",\"last_fault\":" << q(queueUriLog(v.lastFault)) << ",\"owned_item_uris\":[";
            for (size_t i = 0; i < v.ownedUris.size(); ++i) {
                if (i)
                    out << ',';
                out << q(queueUriLog(v.ownedUris[i]));
            }
            out << "]";
            if (v.path == "relay") out << ",\"title\":" << quote(v.title);
            out << '}';
        } else {
            // Preserve the stream diagnostic's established representation.
            out << ",\"occurrence\":0,\"epoch\":0,\"generation\":1,\"owned\":false,\"mirrored_ahead\":0,"
                   "\"last_fallback\":\"\",\"handoff_gap_ms\":-1,\"latched\":false";
            if (v.requested == "queue")
                out << ",\"lms_cli_slow_replies\":0,\"lms_cli_failed_replies\":0";
            out << '}';
        }
        return out.str();
    }
};
inline std::atomic<RoomStatus *> &statusRegistry() {
    static auto *registry = new std::atomic<RoomStatus *>(nullptr);
    return *registry;
}
inline RoomStatus *roomMode() { return statusRegistry().load(); }
inline void setRoomStatus(RoomStatus *value) { statusRegistry() = value; }
} // namespace bridge
