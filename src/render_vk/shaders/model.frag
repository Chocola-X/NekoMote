#version 450

layout(location = 0) in vec2 texture_uv;
layout(location = 1) in vec4 vertex_color;

layout(set = 0, binding = 0) uniform sampler2D atlas;
layout(set = 0, binding = 1) uniform sampler2D alpha_mask;

layout(push_constant) uniform PC {
    vec2 output_size;
    float origin_x;
    float origin_y;
    float scale;
    int flip_x;
    vec2 projection;
    int premultiply;
    int protection_pass;
    int mask_write;
    int use_mask;
    float mask_offset;
    float padding;
    float global_alpha;
    int over_black;
    vec4 atlas_texels;
} pc;

layout(location = 0) out vec4 output_color;

void main() {
    vec4 sampled = textureLod(atlas, texture_uv * pc.atlas_texels.xy + pc.atlas_texels.zw, 0.0);
    if (pc.mask_write != 0) {
        output_color = vec4(pc.mask_write == 2 ? sampled.a : 0.0,
                            pc.mask_write == 1 ? sampled.a : 0.0,
                            pc.mask_write == 3 ? sampled.a : 0.0, 0.0);
        return;
    }
    vec4 col = sampled * vertex_color;
    col.a *= pc.global_alpha;
    if (pc.use_mask != 0)
    {
        vec2 pixel = gl_FragCoord.xy;
        if (pc.projection.y > 0.0) pixel.y = pc.output_size.y - pixel.y;
        precise vec2 mask_uv = pixel / pc.output_size;
        mask_uv.x += pc.mask_offset;
        vec3 m = texture(alpha_mask, mask_uv).rgb;
        int channel = abs(pc.use_mask);
        float coverage = channel == 1 ? m.g : (channel == 2 ? m.r : m.b);
        col.a *= pc.use_mask < 0 ? 1.0 - coverage : coverage;
    }
    if (pc.protection_pass != 0 && col.a < 0.0000001) discard;
    // A full base drawn over opaque black already has the final premultiplied RGB.
    output_color = vec4(pc.premultiply != 0 ? col.rgb * col.a : col.rgb,
                        pc.over_black != 0 ? 1.0 : col.a);
}
