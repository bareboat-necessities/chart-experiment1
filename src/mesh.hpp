#pragma once

#include <cstdint>
#include <vector>

namespace harbor {

struct Vertex {
    // Local metres: east, up from chart datum, south.
    float x, y, z;
    float nx, ny, nz;
    float material; // 0 = bathymetry, 1 = land
};

struct Mesh {
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
};

} // namespace harbor
