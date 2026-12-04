#pragma once

#include <array>
#include <memory>

struct GLFWwindow;

namespace harbor {

struct Mesh;

struct Frame {
    std::array<float, 16> viewProjection{};
    std::array<float, 3> eye{};
    float exaggeration{3.0F};
    float fogDistance{5000.0F};
    float depthRange{40.0F};
};

class Renderer {
public:
    Renderer(GLFWwindow* window, const Mesh& mesh, bool validation = false);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Returns true when a frame is submitted. A minimized window has no framebuffer.
    bool draw(const Frame& frame);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace harbor
