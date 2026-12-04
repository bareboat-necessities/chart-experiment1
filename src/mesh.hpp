#pragma once

#include <cstdint>
#include <vector>

namespace harbor {

// Codes shared with terrain.frag and stored in the mesh cache.
enum class VertexMaterial { water, land, depthFeature, elevationFeature, clearanceFeature };

constexpr float materialCode(VertexMaterial material) {
    return static_cast<float>(material);
}

constexpr bool isTerrainMaterial(float material) {
    return material == materialCode(VertexMaterial::water) ||
        material == materialCode(VertexMaterial::land);
}

struct Vertex {
    // Local metres: east, up from chart datum, south.
    float x, y, z;
    float nx, ny, nz;
    float material;
};

struct Mesh {
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
};

} // namespace harbor
