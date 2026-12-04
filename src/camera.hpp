#pragma once

#include "mesh.hpp"
#include "renderer.hpp"

namespace harbor {

struct Vec3 {
    float x, y, z;
};

class Camera {
public:
    explicit Camera(const Mesh& mesh);

    void reset();
    void toggleTour();
    void togglePause();
    void look(float yawChange, float pitchChange);
    void move(float forward, float side, float vertical, float speedFactor, float seconds);
    void advance(float seconds);
    Frame frame(float aspect, float exaggeration) const;

private:
    void positionTourCamera();

    Vec3 center_{};
    Vec3 eye_{};
    float span_{};
    float radiusX_{}, radiusZ_{};
    float depthRange_{};
    float yaw_{}, pitch_{};
    float tourTime_{};
    bool touring_{true};
    bool paused_{};
};

} // namespace harbor
