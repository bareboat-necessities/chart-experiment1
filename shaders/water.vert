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

layout(location = 0) out vec3 worldPosition;

const vec2 corners[6] = vec2[](
    vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0),
    vec2(-1.0, 1.0), vec2(1.0, -1.0), vec2(1.0, 1.0)
);

void main() {
    // Cover the water that can still be seen through haze. Place the sheet just
    // above the datum so any land triangles at datum occlude it from below.
    vec2 point = frame.eye.xz + corners[gl_VertexIndex] * frame.fogDistance * 1.10;
    worldPosition = vec3(point.x, 0.10, point.y);
    gl_Position = frame.viewProjection * vec4(worldPosition, 1.0);
}
