#include "naim/api/knowledge/knowledge_vault_parts.h"

#include <algorithm>
#include <array>

namespace naim::controller {

namespace {

constexpr auto kControllerParts = std::to_array<std::string_view>({
    "blocks",          "capsules",        "catalog",            "cleanup",
    "client-sync",     "context",         "graph-activity",     "graph-neighborhood",
    "graph-overview",  "heads",           "log-segments",       "markdown-export",
    "markdown-import", "overlays",        "query-route",        "relations",
    "repair",          "replica-merges",  "reviews",            "search",
    "source-ingest",   "sources",
});

constexpr auto kPlaneParts = std::to_array<std::string_view>({
    "blocks",          "capsules",        "catalog",            "client-sync",
    "context",         "graph-activity",  "graph-neighborhood", "graph-overview",
    "heads",           "log-segments",    "markdown-export",    "markdown-import",
    "overlays",        "query-route",     "relations",          "replica-merges",
    "reviews",         "search",          "source-ingest",      "sources",
});

}  // namespace

std::span<const std::string_view> KnowledgeVaultParts::Controller() { return kControllerParts; }

std::span<const std::string_view> KnowledgeVaultParts::Plane() { return kPlaneParts; }

bool KnowledgeVaultParts::IsOpenForController(std::string_view path) {
  return path.starts_with('/') &&
         std::ranges::any_of(kControllerParts, [part = path.substr(1)](std::string_view open) {
           return part.starts_with(open);
         });
}

bool KnowledgeVaultParts::IsOpenForPlane(std::string_view path) {
  if (!path.starts_with('/')) {
    return false;
  }
  path.remove_prefix(1);
  return std::ranges::contains(kPlaneParts, path.substr(0, path.find('/')));
}

}  // namespace naim::controller
