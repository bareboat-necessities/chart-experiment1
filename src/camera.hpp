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
    void setUnderwater(bool enabled);
    void toggleTour();
    void togglePause();
    void look(float yawChange, float pitchChange);
    void move(float forward, float side, float vertical, float speedFactor, float seconds,
              float depthExaggeration);
    void advance(float seconds);
    // Whether advance() moves the camera on its own, so frames must keep coming.
    [[nodiscard]] bool animating() const { return touring_ && !paused_; }
    Frame frame(float aspect, float depthExaggeration, float landExaggeration, TerrainStyle style) const;

private:
    void positionTourCamera();

    Vec3 center_{};
    Vec3 eye_{};
    Vec3 diveFrom_{}, diveTo_{};
    float diveYaw_{}, maxDiveDepth_{};
    float span_{};
    float radiusX_{}, radiusZ_{};
    float depthRange_{};
    float yaw_{}, pitch_{};
    float tourTime_{};
    bool touring_{true};
    bool paused_{};
    bool underwater_{};
};

} // namespace harbor
