#pragma once

#include <array>
#include <cstdint>
#include <memory>

struct GLFWwindow;

namespace harbor {

struct Mesh;

// These values also appear in terrain.frag.
enum class TerrainStyle : std::uint32_t { depth = 0, relief = 1, contours = 2, underwater = 3 };

struct Frame {
    std::array<float, 16> viewProjection{};
    std::array<float, 3> eye{};
    float depthExaggeration{12.0F};
    float fogDistance{5000.0F};
    float depthRange{40.0F};
    TerrainStyle style{TerrainStyle::depth};
    float landExaggeration{1.0F};
};

class Renderer {
public:
    Renderer(GLFWwindow* window, const Mesh& mesh, bool validation = false);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Returns true when a frame is submitted. A minimized window has no framebuffer.
    bool draw(const Frame& frame);
    // True when the last presentation asked for a swapchain rebuild, so the
    // window still needs another frame even if nothing in the scene changed.
    bool needsRedraw() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace harbor
