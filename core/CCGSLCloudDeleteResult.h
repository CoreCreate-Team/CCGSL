#pragma once

#include <string>
#include "nlohmann/json.hpp"

namespace ccgsl::cloud {

struct CloudDeleteReceipt {
    bool accepted = false;
    std::string remoteDelete = "unknown";
    std::string note;
};

// A removed list entry is not proof that the remote bytes have been deleted.
// Older servers and idempotent 404 responses remain supported without that claim.
inline CloudDeleteReceipt decodeCloudDeleteReceipt(int status, const std::string& body)
{
    CloudDeleteReceipt out;
    out.accepted = status == 200 || status == 202 || status == 204 || status == 404;
    if (!out.accepted || status == 204 || status == 404) {
        return out;
    }
    if (status == 202) {
        out.remoteDelete = "pending";
    }
    if (body.size() > 8192) {
        return out;
    }
    try {
        const auto j = nlohmann::json::parse(body);
        if (!j.is_object()) {
            return out;
        }
        if (j.contains("ok") && (!j["ok"].is_boolean() || !j["ok"].get<bool>())) {
            out.accepted = false;
            out.remoteDelete = "unknown";
            return out;
        }
        if (j.contains("note") && j["note"].is_string()) {
            out.note = j["note"].get<std::string>();
        }
        if (status != 202 && j.contains("remoteDelete") && j["remoteDelete"].is_string()) {
            const std::string state = j["remoteDelete"].get<std::string>();
            if (state == "done" || state == "pending") {
                out.remoteDelete = state;
            }
        }
        if (out.remoteDelete == "done" && (j.contains("parts") || j.contains("partsDeleted"))) {
            if (!j.contains("parts") || !j.contains("partsDeleted")
                || !j["parts"].is_number_integer() || !j["partsDeleted"].is_number_integer()) {
                out.remoteDelete = "unknown";
                return out;
            }
            const auto total = j["parts"].get<long long>();
            const auto deleted = j["partsDeleted"].get<long long>();
            if (total < 0 || deleted < 0 || deleted > total) {
                out.remoteDelete = "unknown";
            } else if (deleted < total) {
                out.remoteDelete = "pending";
            }
        }
    } catch (...) {
        // Keep the conservative status when a legacy response is not JSON.
    }
    return out;
}

} // namespace ccgsl::cloud
