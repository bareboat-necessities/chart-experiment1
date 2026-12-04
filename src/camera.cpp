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

struct DiveTrack {
    Vec3 start{}, finish{};
    float yaw{}, maximumDepth{};
};

struct SoundingBin {
    float shallowest{std::numeric_limits<float>::infinity()};
    float deepest{};
    std::size_t vertices{};
};

DiveTrack findDiveTrack(const Mesh& mesh, float x0, float z0, float span, float depthRange) {
    // Coarsen the existing surface for camera placement. Keep a straight run of
    // fully submerged bins so the automated path clears the displayed seabed.
    constexpr int resolution = 56;
    const float spacing = span / resolution;
    std::vector<SoundingBin> bins(resolution * resolution);
    const auto at = [&](int x, int z) -> SoundingBin& { return bins[z * resolution + x]; };
    const auto valid = [](int x, int z) { return x >= 0 && x < resolution && z >= 0 && z < resolution; };

    DiveTrack track;
    for (const auto& vertex : mesh.vertices) {
        if (!isTerrainMaterial(vertex.material)) {
            continue;
        }
        const int x = std::clamp(static_cast<int>((vertex.x - x0) / spacing), 0, resolution - 1);
        const int z = std::clamp(static_cast<int>((vertex.z - z0) / spacing), 0, resolution - 1);
        const float depth = vertex.material == materialCode(VertexMaterial::water) ? -vertex.y : 0.0f;
        auto& bin = at(x, z);
        ++bin.vertices;
        bin.shallowest = std::min(bin.shallowest, depth);
        bin.deepest = std::max(bin.deepest, depth);
        if (depth > track.maximumDepth) {
            track.maximumDepth = depth;
            track.start = track.finish = {vertex.x, -depth * 0.55f, vertex.z};
        }
    }

    constexpr std::array directions{
        std::array{1, 0}, std::array{-1, 0}, std::array{0, 1}, std::array{0, -1},
        std::array{1, 1}, std::array{1, -1}, std::array{-1, 1}, std::array{-1, -1}
    };
    const auto center = [&](int x, int z, float depth) {
        return Vec3{x0 + (x + 0.5f) * spacing, -depth, z0 + (z + 0.5f) * spacing};
    };
    const auto minimumDepth = std::max(0.5f, depthRange * 0.36f);
    float bestScore = 0.0f;
    for (int z = 0; z < resolution; ++z) {
        for (int x = 0; x < resolution; ++x) {
            const auto& entry = at(x, z);
            if (entry.vertices == 0 || entry.shallowest < minimumDepth) {
                continue;
            }
            for (const auto [dx, dz] : directions) {
                const int endX = x + 2 * dx;
                const int endZ = z + 2 * dz;
                if (!valid(endX, endZ)) {
                    continue;
                }
                const auto& middle = at(x + dx, z + dz);
                const auto& end = at(endX, endZ);
                const auto clearance = std::min({entry.shallowest, middle.shallowest, end.shallowest});
                if (middle.vertices == 0 || end.vertices == 0 || clearance < minimumDepth) {
                    continue;
                }
                float bankRelief = 0.0f;
                int bankSide = 0;
                for (int side : {-1, 1}) {
                    const int bankX = x + dx - side * dz;
                    const int bankZ = z + dz + side * dx;
                    if (valid(bankX, bankZ) && at(bankX, bankZ).vertices != 0) {
                        const float relief = clearance - at(bankX, bankZ).shallowest;
                        if (relief > bankRelief) {
                            bankRelief = relief;
                            bankSide = side;
                        }
                    }
                }
                float roomAhead = 0.0f;
                for (int step = 3; step <= 5; ++step) {
                    const int aheadX = x + step * dx;
                    const int aheadZ = z + step * dz;
                    if (!valid(aheadX, aheadZ) || at(aheadX, aheadZ).deepest < minimumDepth) {
                        break;
                    }
                    roomAhead += 0.25f * depthRange;
                }
                const float score = clearance + 0.8f * std::min(bankRelief, 0.7f * clearance) + roomAhead;
                if (score > bestScore) {
                    bestScore = score;
                    const float depth = clearance * 0.56f;
                    track.start = center(x, z, depth);
                    track.finish = center(endX, endZ, depth);
                    track.yaw = std::atan2(static_cast<float>(dx), static_cast<float>(-dz)) + 0.20f * bankSide;
                }
            }
        }
    }
    return track;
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
        if (!isTerrainMaterial(vertex.material)) {
            continue;
        }
        minX = std::min(minX, vertex.x);
        minZ = std::min(minZ, vertex.z);
        maxX = std::max(maxX, vertex.x);
        maxZ = std::max(maxZ, vertex.z);
        if (vertex.material == materialCode(VertexMaterial::water)) {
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
    const auto dive = findDiveTrack(mesh, minX, minZ, span_, depthRange_);
    diveFrom_ = dive.start;
    diveTo_ = dive.finish;
    diveYaw_ = dive.yaw;
    maxDiveDepth_ = dive.maximumDepth;
    reset();
}

void Camera::setUnderwater(bool enabled) {
    const bool canDive = enabled && maxDiveDepth_ > 0.0f;
    if (underwater_ != canDive) {
        underwater_ = canDive;
        reset();
    }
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

void Camera::move(float forward, float side, float vertical, float speedFactor, float seconds,
                  float depthExaggeration) {
    touring_ = false;
    const Vec3 ahead = heading(yaw_, pitch_);
    const Vec3 right = unit(cross(ahead, {0, 1, 0}));
    Vec3 step = ahead * forward + right * side + Vec3{0, vertical, 0};
    if (dot(step, step) > 1.0f) {
        step = unit(step);
    }
    const float speed = underwater_ ? std::clamp(span_ * 0.012f, 2.0f, 80.0f) : span_ * 0.075f;
    if (underwater_) {
        step.y /= depthExaggeration;
    }
    eye_ = eye_ + step * (speed * speedFactor * seconds);
    eye_.y = underwater_ ? std::clamp(eye_.y, -maxDiveDepth_ * 0.85f, -maxDiveDepth_ * 0.01f)
                          : std::max(eye_.y, 1.0f);
}

void Camera::advance(float seconds) {
    if (touring_ && !paused_) {
        tourTime_ = std::fmod(tourTime_ + seconds, 64.0f);
        positionTourCamera();
    }
}

void Camera::positionTourCamera() {
    if (underwater_) {
        const float phase = 2 * pi * (tourTime_ / 64.0f);
        eye_ = diveFrom_ + (diveTo_ - diveFrom_) * (0.5f - 0.42f * std::cos(phase));
        yaw_ = diveYaw_ + 0.18f * std::sin(phase);
        pitch_ = -0.12f + 0.035f * std::sin(phase);
        return;
    }
    const float angle = 2 * pi * (tourTime_ / 64.0f) + 1.05f;
    eye_ = center_ + Vec3{std::cos(angle) * radiusX_,
                         span_ * (0.17f + 0.035f * std::cos(2 * angle)),
                         std::sin(angle) * radiusZ_};
    const Vec3 target = center_ + Vec3{std::cos(angle + 0.80f) * radiusX_ * 0.30f, 0,
                                       std::sin(angle + 0.80f) * radiusZ_ * 0.30f};
    const Vec3 offset = target - eye_;
    yaw_ = std::atan2(offset.x, -offset.z);
    pitch_ = std::atan2(offset.y, std::hypot(offset.x, offset.z));
}

Frame Camera::frame(float aspect, float depthExaggeration, float landExaggeration, TerrainStyle style) const {
    const Vec3 eye{eye_.x, underwater_ ? eye_.y * depthExaggeration : eye_.y, eye_.z};
    const auto farPlane = span_ * 8.0f + std::sqrt(dot(eye, eye));
    const float nearPlane = underwater_ ? 0.2f : std::max(0.5f, span_ * 0.0004f);
    const float fog = underwater_ ? std::clamp(span_ * 0.115f, 80.0f, 1200.0f) : span_ * 1.45f;
    const auto projection = projectionMatrix(aspect, nearPlane, farPlane);
    if (style == TerrainStyle::underwater && !underwater_) {
        style = TerrainStyle::depth;
    }
    return {multiply(projection, viewMatrix(eye, heading(yaw_, pitch_))),
            {eye.x, eye.y, eye.z}, depthExaggeration, fog, depthRange_, style, landExaggeration};
}

} // namespace harbor
