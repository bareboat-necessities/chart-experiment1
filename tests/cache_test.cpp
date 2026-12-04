#include "cache.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {

namespace fs = std::filesystem;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        auto name = (fs::temp_directory_path() / "enc-cache-test.XXXXXX").string();
        if (::mkdtemp(name.data()) == nullptr) {
            throw std::runtime_error("Cannot create cache test directory");
        }
        path_ = name;
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path_, error);
    }

    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

void require(bool condition, std::string_view description) {
    if (!condition) {
        throw std::runtime_error(std::string(description));
    }
}

void writeFile(const fs::path& file, std::string_view contents) {
    std::ofstream output(file, std::ios::binary);
    output << contents;
    output.close();
    require(static_cast<bool>(output), "Could not create test file");
}

void testSourceFingerprint(const fs::path& directory) {
    const auto base = directory / "harbor.000";
    writeFile(base, "original ENC cell contents");
    const auto original = harbor::chartFingerprint(base, 20.0);
    require(harbor::chartFingerprint(base, 21.0) != original, "Grid spacing did not affect key");
    require(harbor::chartFingerprint(base, 20.0, 1.4) != original, "Elevation offset did not affect key");

    writeFile(directory / "unrelated.001", "unrelated update");
    require(harbor::chartFingerprint(base, 20.0) == original, "Unrelated sibling affected key");

    const auto update = directory / "harbor.001";
    writeFile(update, "chart update");
    const auto updated = harbor::chartFingerprint(base, 20.0);
    require(updated != original, "Adding an update did not affect key");
    writeFile(update, "Chart update");
    require(harbor::chartFingerprint(base, 20.0) != updated, "Changing update bytes did not affect key");
    require(fs::remove(update), "Could not remove test chart update");
    require(harbor::chartFingerprint(base, 20.0) == original, "Removing an update did not restore original key");

    writeFile(base, "Original ENC cell contents");
    require(harbor::chartFingerprint(base, 20.0) != original, "Changing base bytes did not affect key");
}

void testCacheFile(const fs::path& directory) {
    const auto cache = directory / "cache" / "harbor.mesh";
    constexpr std::string_view key = "0123456789abcdef";
    const harbor::Mesh mesh{
        {{1.0f, -5.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f},
         {0.0f, -2.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f},
         {1.0f, -5.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f},
         {1.0f, -3.0f, 1.0f, 0.0f, 1.0f, 0.0f, harbor::materialCode(harbor::VertexMaterial::depthFeature)},
         {0.0f, -3.0f, 1.0f, 0.0f, 1.0f, 0.0f, harbor::materialCode(harbor::VertexMaterial::depthFeature)},
         {1.0f, -3.0f, 2.0f, 0.0f, 1.0f, 0.0f, harbor::materialCode(harbor::VertexMaterial::depthFeature)}},
        {0, 1, 2, 3, 4, 5}};

    require(!harbor::readCache(cache, key), "Missing cache file did not miss");
    harbor::writeCache(cache, key, mesh);
    const auto cached = harbor::readCache(cache, key);
    require(cached.has_value(), "Valid cache file did not load");
    require(cached->vertices.size() == mesh.vertices.size() && cached->indices == mesh.indices,
            "Cache did not preserve vertex count and indices");
    require(std::memcmp(cached->vertices.data(), mesh.vertices.data(), mesh.vertices.size() * sizeof(harbor::Vertex)) == 0,
            "Cache did not preserve vertex payload");
    require(!harbor::readCache(cache, "fedcba9876543210"), "Wrong fingerprint did not miss");

    const auto originalSize = fs::file_size(cache);
    fs::resize_file(cache, originalSize - 1);
    require(!harbor::readCache(cache, key), "Truncated payload did not miss");
    harbor::writeCache(cache, key, mesh);

    // Change one value to a different valid float. Only the checksum should reject it.
    std::fstream corrupt(cache, std::ios::in | std::ios::out | std::ios::binary);
    const auto vertexStart = static_cast<std::streamoff>(originalSize -
        mesh.vertices.size() * sizeof(harbor::Vertex) - mesh.indices.size() * sizeof(std::uint32_t));
    corrupt.seekp(vertexStart);
    corrupt.put('\x01');
    corrupt.close();
    require(static_cast<bool>(corrupt), "Could not corrupt cache file as intended");
    require(!harbor::readCache(cache, key), "Corrupted payload did not miss");
    harbor::writeCache(cache, key, mesh);

    auto invalid = mesh;
    invalid.vertices.front().y = std::numeric_limits<float>::quiet_NaN();
    bool rejected = false;
    try {
        harbor::writeCache(cache, key, invalid);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "Writing invalid mesh data did not fail");
    require(harbor::readCache(cache, key).has_value(), "Failed write replaced valid cache");
    require(std::distance(fs::directory_iterator(cache.parent_path()), fs::directory_iterator{}) == 1,
            "Cache directory contains unexpected temporary files");
}

} // namespace

int main() {
    try {
        const TemporaryDirectory temp;
        testSourceFingerprint(temp.path());
        testCacheFile(temp.path());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
