#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::hostd {

// Deletes the files of a Model Library item for a "model-library-delete"
// assignment. storage_root comes from the node configuration, not from the
// assignment. Every path must be inside storage_root, also after symbolic
// links in its parent directories are resolved. All paths are checked before
// the first delete. A missing path is not an error.
//
// Returns {"deleted": [...], "missing": [...]}.
nlohmann::json DeleteModelLibraryPaths(
    const nlohmann::json& paths,
    const std::string& storage_root);

}  // namespace naim::hostd
