#version 450

layout(push_constant) uniform Frame {
    mat4 viewProjection;
    vec3 eye;
    float depthExaggeration;
    float fogDistance;
    float depthRange;
    uint style;
    float landExaggeration;
} frame;

layout(constant_id = 0) const uint srgbAttachment = 1;

layout(location = 0) in vec3 worldPosition;
layout(location = 1) in vec3 reliefNormal;
layout(location = 2) in float depth;
layout(location = 3) flat in float sourceMaterial;
layout(location = 0) out vec4 color;

const uint reliefStyle = 1;
const uint contourStyle = 2;
const uint underwaterStyle = 3;
// Match VertexMaterial in mesh.hpp.
const float landMaterial = 1.0;
const float depthFeatureMaterial = 2.0;
const float elevationFeatureMaterial = 3.0;
const float unknownDepthFeatureMaterial = 5.0;
const float depthLimitFeatureMaterial = 6.0;
// Linear values matching the renderer's sRGB clear color.
const vec3 background = vec3(0.004401, 0.008682, 0.016133);
const vec3 underwaterHaze = vec3(0.019, 0.100, 0.133);
const vec3 landAlbedo = vec3(0.79, 0.66, 0.20);
const vec3 sunDirection = normalize(vec3(-0.86, 0.34, 0.38));

vec3 linearToSrgb(vec3 value) {
    return mix(12.92 * value, 1.055 * pow(value, vec3(1.0 / 2.4)) - 0.055,
               greaterThan(value, vec3(0.0031308)));
}

float isoline(float value, float interval, float gradient) {
    float distanceToLine = abs(fract(value / interval + 0.5) - 0.5) * interval;
    float rate = gradient / interval;
    float contrast = smoothstep(0.0004, 0.002, rate) * (1.0 - smoothstep(0.16, 0.65, rate));
    // A flat depth-area bound can equal a contour value across an entire triangle.
    float width = max(0.0001, gradient);
    return (1.0 - smoothstep(0.25 * width, 1.25 * width, distanceToLine)) * contrast;
}

float caustic(vec2 point) {
    // A small filtered highlight from the surface, independent of the terrain normals.
    float bend = abs(fract(dot(point, vec2(0.026, -0.018))) - 0.5);
    float phase = dot(point, vec2(0.057, 0.044)) + 1.1 * bend;
    float width = fwidth(phase);
    float streak = 1.0 - smoothstep(0.025, 0.18, abs(fract(phase) - 0.5));
    return streak * (1.0 - smoothstep(0.13, 0.55, width));
}

void main() {
    bool underwater = frame.style == underwaterStyle;
    bool feature = sourceMaterial >= depthFeatureMaterial;
    float land = sourceMaterial == landMaterial ? 1.0 : 0.0;
    float water = sourceMaterial == 0.0 ? 1.0 : 0.0;
    vec3 albedo;
    if (feature) {
        if (frame.style == reliefStyle) {
            albedo = vec3(0.86);
        } else if (sourceMaterial == depthFeatureMaterial) {
            albedo = vec3(0.98, 0.26, 0.05);
        } else if (sourceMaterial == elevationFeatureMaterial) {
            albedo = vec3(0.76, 0.35, 0.94);
        } else if (sourceMaterial == unknownDepthFeatureMaterial) {
            albedo = vec3(0.98, 0.035, 0.055);
        } else if (sourceMaterial == depthLimitFeatureMaterial) {
            albedo = vec3(0.21, 0.38, 0.98);
        } else {
            albedo = vec3(0.15, 0.83, 0.95);
        }
    } else if (underwater) {
        // Keep the material nearly uniform so lighting and perspective show shape.
        albedo = mix(vec3(0.31, 0.37, 0.32), 0.52 * landAlbedo, land);
    } else if (frame.style == reliefStyle) {
        albedo = vec3(mix(0.54, 0.48, land));
    } else {
        float depthFraction = sqrt(clamp(depth / frame.depthRange, 0.0, 1.0));
        vec3 shallow = vec3(0.38, 0.58, 0.51);
        vec3 deep = vec3(0.23, 0.36, 0.46);
        vec3 seabed = mix(shallow, deep, depthFraction);
        albedo = mix(seabed, landAlbedo, land);
    }
    if (frame.style == contourStyle) {
        float gradient = fwidth(depth);
        float minor = 0.13 * isoline(depth, 2.0, gradient);
        float major = 0.22 * isoline(depth, 10.0, gradient);
        albedo *= 1.0 - water * max(minor, major);
    }

    // Light from a low angle so slopes facing towards and away from it read distinctly.
    // Evaluate lighting in linear RGB. The sRGB attachment encodes the result on write.
    float direct = max(0.0, dot(normalize(reliefNormal), sunDirection));
    vec3 shaded = albedo * (feature ? 0.62 + 0.48 * direct : 0.14 + 1.45 * direct);
    if (underwater) {
        float shallowLight = 1.0 - 0.55 * clamp(depth / frame.depthRange, 0.0, 1.0);
        shaded *= 1.0 + 0.14 * water * shallowLight * caustic(worldPosition.xz);
    }
    vec3 offset = frame.eye - worldPosition;
    float distanceRatio = dot(offset, offset) / (frame.fogDistance * frame.fogDistance);
    float transmission = max(0.0, 1.0 - 2.3 * distanceRatio);
    float haze = underwater ? 1.0 - transmission * transmission
                            : 0.88 * smoothstep(0.35, 1.0, distanceRatio);
    vec3 fogColor = underwater ? underwaterHaze : background;
    vec3 result = clamp(mix(shaded, fogColor, haze), 0.0, 1.0);
    color = vec4(srgbAttachment != 0 ? result : linearToSrgb(result), 1.0);
}
