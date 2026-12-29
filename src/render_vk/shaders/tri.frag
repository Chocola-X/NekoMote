#version 450

layout(push_constant) uniform PC {
    vec4 params0;
    vec4 params1;
} pc;

// Match the shared Vulkan 1.0 UI vertex interface for solid triangles too.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag;

void main() {
    frag = pc.params1;
}
