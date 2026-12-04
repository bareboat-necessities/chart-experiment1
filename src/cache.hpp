#pragma once

#include "mesh.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace harbor {

// Includes the contents of the base cell and its sibling updates, grid size, and cache schema.
std::string chartFingerprint(const std::filesystem::path& cell, double gridMeters);

// Unavailable, mismatched, or damaged files are cache misses.
std::optional<Mesh> readCache(const std::filesystem::path& file, std::string_view fingerprint);

// Publish a complete cache file atomically. I/O failures throw and leave the old file intact.
void writeCache(const std::filesystem::path& file, std::string_view fingerprint, const Mesh& mesh);

} // namespace harbor
