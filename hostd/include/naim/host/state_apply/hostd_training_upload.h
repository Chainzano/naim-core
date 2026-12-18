#pragma once

#include <functional>
#include <string>
#include <nlohmann/json.hpp>

namespace naim::hostd {
// The callback uses the existing encrypted worker control session. File bytes
// are written on storage; only offsets, checksums and status enter progress.
nlohmann::json ReceiveTrainingUpload(
    const std::string& storage_root, const std::string& upload_id,
    int assignment_id,
    const std::function<nlohmann::json(const nlohmann::json&)>& exchange,
    const std::function<void(const nlohmann::json&)>& progress);
}  // namespace naim::hostd
