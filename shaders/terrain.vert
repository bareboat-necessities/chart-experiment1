#version 450

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in float material;

layout(push_constant) uniform Frame {
    mat4 viewProjection;
    vec3 eye;
    float depthExaggeration;
    float fogDistance;
    float depthRange;
    uint style;
    float landExaggeration;
} frame;

layout(location = 0) out vec3 worldPosition;
layout(location = 1) out vec3 reliefNormal;
layout(location = 2) out float depth;
layout(location = 3) flat out float sourceMaterial;

// Match VertexMaterial in mesh.hpp.
const float waterMaterial = 0.0;
const float depthFeatureMaterial = 2.0;
const float unknownDepthFeatureMaterial = 5.0;
const float depthLimitFeatureMaterial = 6.0;

void main() {
    const bool depthReferenced = material == waterMaterial || material == depthFeatureMaterial ||
        material == depthLimitFeatureMaterial;
    const float exaggeration = material == unknownDepthFeatureMaterial ? 1.0 :
        (depthReferenced ? frame.depthExaggeration : frame.landExaggeration);
    worldPosition = vec3(position.x, position.y * exaggeration, position.z);
    reliefNormal = vec3(normal.x, normal.y / exaggeration, normal.z);
    depth = -position.y;
    sourceMaterial = material;
    gl_Position = frame.viewProjection * vec4(worldPosition, 1.0);
}
