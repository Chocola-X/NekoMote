#version 450

layout(location = 0) out vec2 texture_uv;

layout(push_constant) uniform PC {
    float global_alpha;
    int premultiplied;
    int top_left;
} pc;

void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    // The group texture is bottom-up even on a native top-left surface.
    texture_uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    if (pc.top_left != 0) gl_Position.y = -gl_Position.y;
}
