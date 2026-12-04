#include "cache.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <unistd.h>

namespace harbor {
namespace {

namespace fs = std::filesystem;

// Bump this when either the encoding or terrain generation changes. The tag is
// also included in the fingerprint so differently versioned viewers can coexist.
constexpr std::array<char, 8> formatTag{'E', 'N', 'C', 'M', 'E', 'S', 'H', '5'};
constexpr std::size_t fingerprintLength = 16;
constexpr std::size_t vertexCountOffset = formatTag.size() + fingerprintLength;
constexpr std::size_t indexCountOffset = vertexCountOffset + sizeof(std::uint32_t);
constexpr std::size_t checksumOffset = indexCountOffset + sizeof(std::uint32_t);
constexpr std::size_t headerSize = checksumOffset + sizeof(std::uint64_t);

constexpr std::uint32_t maxVertices = 4'194'304;
constexpr std::uint32_t maxIndices = 25'165'824;
constexpr std::size_t blockSize = 64 * 1024;
constexpr std::size_t vertexSize = 7 * sizeof(std::uint32_t);

// The wire payload uses seven binary32 values per vertex and 32-bit unsigned
// indices, all little endian. The native layout is checked so on
// little-endian machines the arrays can be read directly into GPU upload storage.
static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == sizeof(std::uint32_t));
static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == sizeof(std::uint64_t));
static_assert(std::is_standard_layout_v<Vertex> && std::is_trivially_copyable_v<Vertex>);
static_assert(sizeof(Vertex) == vertexSize);
static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big);

template <class UInt>
void putInteger(std::span<std::byte> bytes, UInt value) {
    for (std::size_t i = 0; i < sizeof(UInt); ++i) {
        bytes[i] = std::byte((value >> (8 * i)) & 0xffu);
    }
}

template <class UInt>
UInt getInteger(std::span<const std::byte> bytes) {
    UInt value = 0;
    for (std::size_t i = 0; i < sizeof(UInt); ++i) {
        value |= std::to_integer<UInt>(bytes[i]) << (8 * i);
    }
    return value;
}

class Checksum {
public:
    void add(std::span<const std::byte> bytes) {
        for (const auto byte : bytes) {
            value_ ^= std::to_integer<std::uint64_t>(byte);
            value_ *= 1'099'511'628'211ULL;
        }
    }

    void addInteger(std::uint64_t value) {
        std::array<std::byte, sizeof(value)> bytes;
        putInteger(bytes, value);
        add(bytes);
    }

    [[nodiscard]] std::uint64_t value() const { return value_; }

private:
    // FNV-1a 64. The cache checksum detects stale/damaged local data.
    std::uint64_t value_ = 14'695'981'039'346'656'037ULL;
};

constexpr std::string_view hexDigits = "0123456789abcdef";

std::string hexFingerprint(std::uint64_t value) {
    std::string result(fingerprintLength, '0');
    for (auto it = result.rbegin(); it != result.rend(); ++it) {
        *it = hexDigits[value & 0xfu];
        value >>= 4;
    }
    return result;
}

bool validFingerprint(std::string_view fingerprint) {
    return fingerprint.size() == fingerprintLength &&
        fingerprint.find_first_not_of(hexDigits) == std::string_view::npos;
}

int updateNumber(const fs::path& path) {
    const auto extension = path.extension().string();
    if (extension.size() != 4 || extension.find_first_not_of("0123456789", 1) != std::string::npos) {
        return -1;
    }
    return (extension[1] - '0') * 100 + (extension[2] - '0') * 10 + extension[3] - '0';
}

void addFile(Checksum& checksum, const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size < 0 || !input.seekg(0)) {
        throw std::runtime_error("Cannot read terrain source " + path.string());
    }
    checksum.addInteger(static_cast<std::uint64_t>(size));

    auto remaining = static_cast<std::streamoff>(size);
    std::array<char, blockSize> buffer;
    while (remaining > 0) {
        const auto count = std::min(remaining, static_cast<std::streamoff>(buffer.size()));
        if (!input.read(buffer.data(), count)) {
            throw std::runtime_error("Cannot read terrain source " + path.string());
        }
        checksum.add(std::as_bytes(std::span(buffer).first(static_cast<std::size_t>(count))));
        remaining -= count;
    }
    if (input.peek() != std::char_traits<char>::eof() || input.bad()) {
        throw std::runtime_error("Terrain source changed while reading " + path.string());
    }
}

bool validCounts(std::size_t vertices, std::size_t indices) {
    return vertices >= 3 && vertices <= maxVertices && indices >= 3 &&
        indices <= maxIndices && indices % 3 == 0;
}

bool validMesh(const Mesh& mesh) {
    return validCounts(mesh.vertices.size(), mesh.indices.size()) &&
        std::ranges::all_of(mesh.vertices, [](const Vertex& v) {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
                std::isfinite(v.nx) && std::isfinite(v.ny) && std::isfinite(v.nz) &&
                (isTerrainMaterial(v.material) ||
                 v.material == materialCode(VertexMaterial::depthFeature) ||
                 v.material == materialCode(VertexMaterial::elevationFeature) ||
                 v.material == materialCode(VertexMaterial::clearanceFeature) ||
                 v.material == materialCode(VertexMaterial::unknownDepthFeature) ||
                 v.material == materialCode(VertexMaterial::depthLimitFeature));
        }) &&
        std::ranges::all_of(mesh.indices, [&mesh](std::uint32_t index) {
            return index < mesh.vertices.size();
        });
}

void convertEndian(std::span<std::byte> bytes) {
    if constexpr (std::endian::native == std::endian::big) {
        for (std::size_t i = 0; i < bytes.size(); i += sizeof(std::uint32_t)) {
            std::ranges::reverse(bytes.subspan(i, sizeof(std::uint32_t)));
        }
    }
}

template <class Consumer>
void littleEndianBlocks(std::span<const std::byte> bytes, Consumer consume) {
    if constexpr (std::endian::native == std::endian::little) {
        consume(bytes);
    } else {
        std::array<std::byte, blockSize> scratch;
        while (!bytes.empty()) {
            const auto size = std::min(bytes.size(), scratch.size());
            auto block = std::span(scratch).first(size);
            std::ranges::copy(bytes.first(size), block.begin());
            convertEndian(block);
            consume(block);
            bytes = bytes.subspan(size);
        }
    }
}

bool read(std::istream& input, std::span<std::byte> bytes) {
    return static_cast<bool>(input.read(reinterpret_cast<char*>(bytes.data()),
                                        static_cast<std::streamsize>(bytes.size())));
}

class PendingFile {
public:
    explicit PendingFile(const fs::path& destination) : name_(destination.string() + ".tmp.XXXXXX") {
        descriptor_ = ::mkstemp(name_.data());
        if (descriptor_ < 0) {
            throw std::system_error(errno, std::generic_category(), "Cannot create cache file " + name_);
        }
    }

    PendingFile(const PendingFile&) = delete;
    PendingFile& operator=(const PendingFile&) = delete;

    ~PendingFile() {
        if (descriptor_ >= 0) {
            ::close(descriptor_);
        }
        if (!name_.empty()) {
            ::unlink(name_.c_str());
        }
    }

    void write(std::span<const std::byte> bytes) const {
        while (!bytes.empty()) {
            const auto size = ::write(descriptor_, bytes.data(), bytes.size());
            if (size < 0 && errno == EINTR) {
                continue;
            }
            if (size <= 0) {
                throw std::system_error(size < 0 ? errno : EIO, std::generic_category(), "Cannot write cache file");
            }
            bytes = bytes.subspan(static_cast<std::size_t>(size));
        }
    }

    void publish(const fs::path& destination) {
        if (::close(std::exchange(descriptor_, -1)) < 0) {
            throw std::system_error(errno, std::generic_category(), "Cannot close cache file");
        }
        fs::rename(name_, destination);
        name_.clear();
    }

private:
    std::string name_;
    int descriptor_ = -1;
};

} // namespace

std::string chartFingerprint(const fs::path& cell, double gridMeters, double elevationOffsetMeters,
                             std::span<const ElevationRaster> rasters) {
    if (updateNumber(cell) != 0 || !fs::is_regular_file(cell)) {
        throw std::invalid_argument("Expected an ENC base cell (.000) at " + cell.string());
    }
    if (!std::isfinite(gridMeters) || gridMeters <= 0.0) {
        throw std::invalid_argument("The terrain grid spacing must be positive and finite");
    }
    if (!std::isfinite(elevationOffsetMeters)) {
        throw std::invalid_argument("The chart elevation offset must be finite");
    }

    const auto directory = cell.has_parent_path() ? cell.parent_path() : fs::path(".");
    const auto stem = cell.stem();
    std::vector<std::pair<int, fs::path>> files{{0, cell}};
    for (const auto& entry : fs::directory_iterator(directory)) {
        const auto& candidate = entry.path();
        const int number = updateNumber(candidate);
        if (number > 0 && candidate.stem() == stem && entry.is_regular_file()) {
            files.emplace_back(number, candidate);
        }
    }
    std::ranges::sort(files, {}, &std::pair<int, fs::path>::first);

    Checksum checksum;
    checksum.add(std::as_bytes(std::span(formatTag)));
    checksum.addInteger(std::bit_cast<std::uint64_t>(gridMeters));
    checksum.addInteger(std::bit_cast<std::uint64_t>(elevationOffsetMeters + 0.0));
    checksum.addInteger(files.size());
    for (const auto& [number, path] : files) {
        checksum.addInteger(static_cast<std::uint64_t>(number));
        addFile(checksum, path);
    }
    checksum.addInteger(rasters.size());
    for (const auto& raster : rasters) {
        if (!std::isfinite(raster.offsetMeters)) {
            throw std::invalid_argument("The DEM elevation offset must be finite");
        }
        checksum.addInteger(std::bit_cast<std::uint64_t>(raster.offsetMeters + 0.0));
        auto dependencies = elevationRasterDependencies(raster.path);
        std::ranges::sort(dependencies);
        checksum.addInteger(dependencies.size());
        for (const auto& dependency : dependencies) {
            // The filename carries coordinates for SRTM tiles.
            const auto name = dependency.filename().string();
            checksum.addInteger(name.size());
            checksum.add(std::as_bytes(std::span(name)));
            addFile(checksum, dependency);
        }
    }
    return hexFingerprint(checksum.value());
}

std::optional<Mesh> readCache(const fs::path& file, std::string_view fingerprint) {
    std::error_code error;
    if (!validFingerprint(fingerprint) || !fs::is_regular_file(file, error)) {
        return std::nullopt;
    }

    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size < static_cast<std::streamoff>(headerSize) || !input.seekg(0)) {
        return std::nullopt;
    }

    std::array<std::byte, headerSize> header;
    const auto expectedTag = std::as_bytes(std::span(formatTag));
    const auto expectedFingerprint = std::as_bytes(std::span(fingerprint));
    const auto data = std::span(header);
    if (!read(input, data) || !std::ranges::equal(expectedTag, data.first(formatTag.size())) ||
        !std::ranges::equal(expectedFingerprint, data.subspan(formatTag.size(), fingerprintLength))) {
        return std::nullopt;
    }

    const auto vertexCount = getInteger<std::uint32_t>(data.subspan(vertexCountOffset));
    const auto indexCount = getInteger<std::uint32_t>(data.subspan(indexCountOffset));
    if (!validCounts(vertexCount, indexCount)) {
        return std::nullopt;
    }
    const auto expectedSize = headerSize + vertexCount * vertexSize + indexCount * sizeof(std::uint32_t);
    if (size != static_cast<std::streamoff>(expectedSize)) {
        return std::nullopt;
    }

    Mesh mesh;
    mesh.vertices.resize(vertexCount);
    mesh.indices.resize(indexCount);
    const auto vertices = std::as_writable_bytes(std::span(mesh.vertices));
    const auto indices = std::as_writable_bytes(std::span(mesh.indices));
    if (!read(input, vertices) || !read(input, indices) || input.peek() != std::char_traits<char>::eof() || input.bad()) {
        return std::nullopt;
    }

    Checksum checksum;
    checksum.add(data.first(checksumOffset));
    checksum.add(vertices);
    checksum.add(indices);
    if (checksum.value() != getInteger<std::uint64_t>(data.subspan(checksumOffset))) {
        return std::nullopt;
    }
    convertEndian(vertices);
    convertEndian(indices);
    if (!validMesh(mesh)) {
        return std::nullopt;
    }
    return mesh;
}

void writeCache(const fs::path& file, std::string_view fingerprint, const Mesh& mesh) {
    if (!validFingerprint(fingerprint) || !validMesh(mesh)) {
        throw std::invalid_argument("Cannot cache an invalid terrain mesh or fingerprint");
    }

    std::array<std::byte, headerSize> header;
    const auto data = std::span(header);
    std::ranges::copy(std::as_bytes(std::span(formatTag)), data.begin());
    std::ranges::copy(std::as_bytes(std::span(fingerprint)), data.subspan(formatTag.size()).begin());
    putInteger(data.subspan(vertexCountOffset), static_cast<std::uint32_t>(mesh.vertices.size()));
    putInteger(data.subspan(indexCountOffset), static_cast<std::uint32_t>(mesh.indices.size()));

    const auto vertices = std::as_bytes(std::span(mesh.vertices));
    const auto indices = std::as_bytes(std::span(mesh.indices));
    Checksum checksum;
    checksum.add(data.first(checksumOffset));
    littleEndianBlocks(vertices, [&checksum](auto block) { checksum.add(block); });
    littleEndianBlocks(indices, [&checksum](auto block) { checksum.add(block); });
    putInteger(data.subspan(checksumOffset), checksum.value());

    if (file.has_parent_path()) {
        fs::create_directories(file.parent_path());
    }
    PendingFile pending(file);
    pending.write(data);
    littleEndianBlocks(vertices, [&pending](auto block) { pending.write(block); });
    littleEndianBlocks(indices, [&pending](auto block) { pending.write(block); });
    pending.publish(file);
}

} // namespace harbor
