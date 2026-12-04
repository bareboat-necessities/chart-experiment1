#include "camera.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace harbor {
namespace {

constexpr auto pi = std::numbers::pi_v<float>;

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 v, float scale) { return {v.x * scale, v.y * scale, v.z * scale}; }

float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
Vec3 unit(Vec3 v) { return v * (1.0f / std::sqrt(dot(v, v))); }

Vec3 heading(float yaw, float pitch) {
    return {std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw)};
}

using Mat4 = std::array<float, 16>;

Mat4 multiply(const Mat4& a, const Mat4& b) {
    Mat4 result{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            for (int k = 0; k < 4; ++k) {
                result[col * 4 + row] += a[k * 4 + row] * b[col * 4 + k];
            }
        }
    }
    return result;
}

Mat4 viewMatrix(Vec3 eye, Vec3 direction) {
    const Vec3 right = unit(cross(direction, {0, 1, 0}));
    const Vec3 up = cross(right, direction);
    return {
        right.x, up.x, -direction.x, 0,
        right.y, up.y, -direction.y, 0,
        right.z, up.z, -direction.z, 0,
        -dot(right, eye), -dot(up, eye), dot(direction, eye), 1
    };
}

Mat4 projectionMatrix(float aspect, float nearPlane, float farPlane) {
    const float focalLength = 1.0f / std::tan(54.0f * pi / 360.0f);
    const float depthScale = farPlane / (nearPlane - farPlane);
    return {
        focalLength / aspect, 0, 0, 0,
        0, -focalLength, 0, 0,
        0, 0, depthScale, -1,
        0, 0, nearPlane * depthScale, 0
    };
}

} // namespace

Camera::Camera(const Mesh& mesh) {
    const float infinity = std::numeric_limits<float>::infinity();
    float minX = infinity, minZ = infinity, maxX = -infinity, maxZ = -infinity;
    std::size_t wetCount = 0;
    double wetX = 0, wetZ = 0;
    std::vector<float> depths;
    for (const auto& vertex : mesh.vertices) {
        minX = std::min(minX, vertex.x);
        minZ = std::min(minZ, vertex.z);
        maxX = std::max(maxX, vertex.x);
        maxZ = std::max(maxZ, vertex.z);
        if (vertex.material == 0) {
            ++wetCount;
            wetX += vertex.x;
            wetZ += vertex.z;
            depths.push_back(-vertex.y);
        }
    }
    if (wetCount == 0) {
        throw std::runtime_error("The terrain has no bathymetry to fly over");
    }
    auto percentile = depths.begin() + static_cast<std::ptrdiff_t>((depths.size() - 1) * 9 / 10);
    std::nth_element(depths.begin(), percentile, depths.end());
    depthRange_ = std::max(*percentile, 4.0f);

    const auto count = static_cast<double>(wetCount);
    center_ = {static_cast<float>(wetX / count), 0, static_cast<float>(wetZ / count)};
    span_ = std::max({maxX - minX, maxZ - minZ, 20.0f});
    radiusX_ = std::max((maxX - minX) * 0.38f, span_ * 0.20f);
    radiusZ_ = std::max((maxZ - minZ) * 0.38f, span_ * 0.20f);
    reset();
}

void Camera::reset() {
    touring_ = true;
    paused_ = false;
    tourTime_ = 0;
    positionTourCamera();
}

void Camera::toggleTour() {
    touring_ = !touring_;
    paused_ = false;
    if (touring_) {
        positionTourCamera();
    }
}

void Camera::togglePause() { paused_ = !paused_; }

void Camera::look(float yawChange, float pitchChange) {
    touring_ = false;
    yaw_ = std::remainder(yaw_ + yawChange, 2 * pi);
    pitch_ = std::clamp(pitch_ + pitchChange, -1.53f, 1.53f);
}

void Camera::move(float forward, float side, float vertical, float speedFactor, float seconds) {
    touring_ = false;
    const Vec3 ahead = heading(yaw_, pitch_);
    const Vec3 right = unit(cross(ahead, {0, 1, 0}));
    Vec3 step = ahead * forward + right * side + Vec3{0, vertical, 0};
    if (dot(step, step) > 1.0f) {
        step = unit(step);
    }
    eye_ = eye_ + step * (span_ * 0.075f * speedFactor * seconds);
    eye_.y = std::max(eye_.y, 1.0f);
}

void Camera::advance(float seconds) {
    if (touring_ && !paused_) {
        tourTime_ = std::fmod(tourTime_ + seconds, 64.0f);
        positionTourCamera();
    }
}

void Camera::positionTourCamera() {
    const float angle = 2 * pi * (tourTime_ / 64.0f) + 1.05f;
    eye_ = center_ + Vec3{std::cos(angle) * radiusX_,
                         span_ * (0.24f + 0.045f * std::cos(2 * angle)),
                         std::sin(angle) * radiusZ_};
    const Vec3 target = center_ + Vec3{std::cos(angle + 0.80f) * radiusX_ * 0.30f, 0,
                                       std::sin(angle + 0.80f) * radiusZ_ * 0.30f};
    const Vec3 offset = target - eye_;
    yaw_ = std::atan2(offset.x, -offset.z);
    pitch_ = std::atan2(offset.y, std::hypot(offset.x, offset.z));
}

Frame Camera::frame(float aspect, float exaggeration) const {
    const auto farPlane = span_ * 8.0f + std::sqrt(dot(eye_, eye_));
    const auto projection = projectionMatrix(aspect, std::max(0.5f, span_ * 0.0004f), farPlane);
    return {multiply(projection, viewMatrix(eye_, heading(yaw_, pitch_))),
            {eye_.x, eye_.y, eye_.z}, exaggeration, span_ * 1.1f, depthRange_};
}

} // namespace harbor
