#version 450

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in float material;

layout(push_constant) uniform Frame {
    mat4 viewProjection;
    vec3 eye;
    float exaggeration;
    float fogDistance;
    float depthRange;
    uint style;
} frame;

layout(location = 0) out vec3 worldPosition;
layout(location = 1) out vec3 reliefNormal;
layout(location = 2) out float depth;
layout(location = 3) flat out float sourceMaterial;

void main() {
    worldPosition = vec3(position.x, position.y * frame.exaggeration, position.z);
    reliefNormal = vec3(normal.x, normal.y / frame.exaggeration, normal.z);
    depth = -position.y;
    sourceMaterial = material;
    gl_Position = frame.viewProjection * vec4(worldPosition, 1.0);
}
