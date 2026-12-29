#version 450

layout(location = 0) in vec2 texture_uv;
layout(set = 0, binding = 0) uniform sampler2D scene;

layout(push_constant) uniform PC {
    float global_alpha;
    int premultiplied;
    layout(offset = 12) int over_black;
} pc;

layout(location = 0) out vec4 output_color;

void main() {
    vec4 c = texture(scene, texture_uv);
    if (pc.premultiplied != 0) {
        output_color = c * pc.global_alpha;
    } else {
        c.a *= pc.global_alpha;
        if (c.a <= 0.003) {
            if (pc.over_black == 0) discard;
            c.a = 0.0;
        }
        output_color = vec4(c.rgb * c.a, c.a);
    }
    if (pc.over_black != 0) output_color.a = 1.0;
}
