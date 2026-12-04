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
layout(location = 0) out vec4 color;

const vec3 underwaterHaze = vec3(0.019, 0.100, 0.133);

float wave(float phase) {
    // Suppress detail where small ripples converge toward the horizon.
    return sin(phase) * (1.0 - smoothstep(0.40, 1.80, fwidth(phase)));
}

vec3 linearToSrgb(vec3 value) {
    return mix(12.92 * value, 1.055 * pow(value, vec3(1.0 / 2.4)) - 0.055,
               greaterThan(value, vec3(0.0031308)));
}

void main() {
    vec3 ray = worldPosition - frame.eye;
    float distanceSquared = max(dot(ray, ray), 0.0001);
    float elevation = ray.y * inversesqrt(distanceSquared);
    float overhead = smoothstep(0.02, 0.72, elevation);
    float phase = dot(worldPosition.xz, vec2(0.035, 0.083));
    float bend = wave(dot(worldPosition.xz, vec2(0.023, -0.051)));
    float ripple = wave(phase + 1.35 * bend)
                 + 0.40 * wave(dot(worldPosition.xz, vec2(0.19, 0.071)));

    vec3 surface = mix(vec3(0.026, 0.19, 0.27), vec3(0.095, 0.43, 0.52),
                       clamp(0.13 + 0.74 * overhead + 0.10 * ripple, 0.0, 1.0));
    float distanceRatio = distanceSquared / (frame.fogDistance * frame.fogDistance);
    float transmission = max(0.0, 1.0 - 2.3 * distanceRatio);
    vec3 result = mix(underwaterHaze, surface, transmission * transmission);
    color = vec4(srgbAttachment != 0 ? result : linearToSrgb(result), 1.0);
}
