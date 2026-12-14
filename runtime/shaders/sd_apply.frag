#version 460
#extension GL_GOOGLE_include_directive : require
// Lighting passes, step 6 (runtime/vk_ao.c): after the game's lighting, the light that arrives from nearby surfaces
// times the surface's own colour is added to the light target. f.rt.w: a debug view instead.
#include "sd_common.glsl"
layout(binding = 1) uniform sampler2D depth_tex;
layout(binding = 2) uniform sampler2D z_tex;
layout(binding = 3) uniform sampler2D in_tex;
layout(binding = 4) uniform sampler2D albedo_tex;   // .rgb colour
layout(binding = 5) uniform sampler2D props_tex;    // .y metal, .w the material's occlusion
layout(binding = 6) uniform sampler2D vis_tex;
layout(location = 0) out vec4 o_color;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy), dim = ivec2(f.size.zw);
    float z = view_z(texelFetch(depth_tex, p, 0).r);
    if (z == 0.0) discard;
    vec2 t = vec2(p) * 0.5;
    ivec2 b = ivec2(floor(t));
    vec2 fr = fract(t);
    vec3 c = vec3(0);
    float w = 0.0, tol = 1.0 / (0.004 * abs(z) + 1e-4);
    for (int i = 0; i < 4; i++) {
        ivec2 o = ivec2(i & 1, i >> 1), q = min(b + o, dim - 1);
        float g = (o.x == 1 ? fr.x : 1.0 - fr.x) * (o.y == 1 ? fr.y : 1.0 - fr.y) + 0.001;
        g *= 1e-4 + exp(-abs(texelFetch(z_tex, q, 0).r - z) * tol);
        c += g * texelFetch(in_tex, q, 0).rgb, w += g;
    }
    c /= w;
    vec4 al = texelFetch(albedo_tex, p, 0), pr = texelFetch(props_tex, p, 0);
    vec3 add = c * al.rgb * ((1.0 - pr.y) * pr.w * f.gi.x);
    int dbg = int(f.rt.w);
    if (dbg == 1) add = vec3(texelFetch(vis_tex, p, 0).x);
    else if (dbg == 2) add = c * f.gi.x;
    else if (dbg == 3) add = vec3(texelFetch(vis_tex, p, 0).y * 2.0 - 1.0);
    o_color = vec4(add, 1);
}
