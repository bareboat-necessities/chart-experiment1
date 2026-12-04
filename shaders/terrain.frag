#version 450

layout(push_constant) uniform Frame {
    mat4 viewProjection;
    vec3 eye;
    float exaggeration;
    float fogDistance;
    float depthRange;
} frame;

layout(constant_id = 0) const uint srgbAttachment = 1;

layout(location = 0) in vec3 worldPosition;
layout(location = 1) in vec3 reliefNormal;
layout(location = 2) in float depth;
layout(location = 3) in float land;
layout(location = 0) out vec4 color;

const vec3 background = vec3(0.055, 0.091, 0.134);

vec3 srgbToLinear(vec3 value) {
    return mix(value / 12.92, pow((value + 0.055) / 1.055, vec3(2.4)),
               greaterThan(value, vec3(0.04045)));
}

vec3 bathymetryPalette(float t) {
    const vec3 shoal = vec3(0.39, 0.82, 0.72);
    const vec3 shelf = vec3(0.13, 0.58, 0.64);
    const vec3 slope = vec3(0.13, 0.34, 0.52);
    const vec3 basin = vec3(0.11, 0.18, 0.35);
    if (t < 0.30) return mix(shoal, shelf, t / 0.30);
    if (t < 0.68) return mix(shelf, slope, (t - 0.30) / 0.38);
    return mix(slope, basin, (t - 0.68) / 0.32);
}

float isoline(float value, float interval, float gradient) {
    float distanceToLine = abs(fract(value / interval + 0.5) - 0.5) * interval;
    float rate = gradient / interval;
    float contrast = smoothstep(0.0004, 0.002, rate) * (1.0 - smoothstep(0.16, 0.65, rate));
    // A flat depth-area bound can equal a contour value across an entire triangle.
    float width = max(0.0001, gradient);
    return (1.0 - smoothstep(0.25 * width, 1.25 * width, distanceToLine)) * contrast;
}

void main() {
    float gradient = fwidth(depth);
    float depthFraction = clamp(depth / frame.depthRange, 0.0, 1.0);
    vec3 water = bathymetryPalette(sqrt(depthFraction));
    // Thin 2 m contours, with every fifth line emphasized.
    water = mix(water, vec3(0.46, 0.79, 0.81), isoline(depth, 2.0, gradient) * 0.22);
    water = mix(water, vec3(0.66, 0.88, 0.85), isoline(depth, 10.0, gradient) * 0.34);
    vec3 dryLand = vec3(0.29, 0.29, 0.23);
    vec3 pigment = mix(water, dryLand, smoothstep(0.10, 0.90, land));
    float sun = max(0.0, dot(normalize(reliefNormal), normalize(vec3(-0.56, 0.67, -0.47))));
    vec3 shaded = pigment * (0.72 + 0.35 * sun);
    float air = smoothstep(frame.fogDistance * 0.38, frame.fogDistance,
                           distance(frame.eye, worldPosition)) * 0.90;
    vec3 result = clamp(mix(shaded, background, air), 0.0, 1.0);
    color = vec4(srgbAttachment != 0 ? srgbToLinear(result) : result, 1.0);
}
