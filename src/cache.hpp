#pragma once

#include "mesh.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace harbor {

// Includes the base cell, updates, grid spacing, elevation offset, and cache schema.
std::string chartFingerprint(const std::filesystem::path& cell, double gridMeters,
                             double elevationOffsetMeters = 0.0);

// Unavailable, mismatched, or damaged files are cache misses.
std::optional<Mesh> readCache(const std::filesystem::path& file, std::string_view fingerprint);

// Publish a complete cache file atomically. I/O failures throw and leave the old file intact.
void writeCache(const std::filesystem::path& file, std::string_view fingerprint, const Mesh& mesh);

} // namespace harbor
