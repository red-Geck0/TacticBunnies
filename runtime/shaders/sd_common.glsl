// Shared by the lighting passes of runtime/vk_ao.c: the frame block and the reconstruction of positions.
// The game's matrices are written for row vectors; loaded as they are, GLSL's column vectors multiply from the right.
// The replay's images have row 0 at the top (ndc y = +1).
layout(binding = 0, std140) uniform Frame {
    mat4 view, inv_view;     // world <-> view
    mat4 prev;               // this frame's view space to last frame's clip space
    mat4 prev_view;          // this frame's view space to last frame's view space
    vec4 zc;                 // view z = (d a + b) / (d c + e) of a depth value d
    vec4 proj;               // x = z (ndc.x x + y), y = z (ndc.y z + w)
    vec4 size;               // scene width, height; the trace's width, height
    vec4 ao;                 // radius, power, strength, largest radius in trace pixels
    vec4 gi;                 // strength, largest light, slices, steps
    vec4 misc;               // frame number, history valid, clip depth is -1..1, focal length (1 / tan half fov)
    vec4 sun;                // direction to the sun (world), its size
    vec4 sun_color;          // its light, .w: 1 the trace answers for the sun's shadow
    vec4 rt;                 // ray length, light rays, a hit's colour under the sun, debug view
    uvec4 rta;               // the addresses of the triangles' structure and of the solid triangles
    uvec2 rta_cut;           // and of the alpha-tested ones
    vec2 jitter;             // how far the upscaler moved the scene in the picture, in pixels; the matrices do not have it
} f;

float view_z(float d) {   // 0: the sky (the far plane of the reversed depth)
    if (d <= 0.0) return 0.0;
    if (f.misc.z > 0.5) d = d * 2.0 - 1.0;
    return (d * f.zc.x + f.zc.y) / (d * f.zc.z + f.zc.w);
}

vec3 view_pos(vec2 uv, float z) {
    vec2 n = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return z * vec3(n.x * f.proj.x + f.proj.y, n.y * f.proj.z + f.proj.w, 1.0);
}

vec3 unpack_normal(vec4 t) {   // the G-buffer's world normal
    vec3 n = t.xyz - 0.499511;
    return n * inversesqrt(max(dot(n, n), 1e-8));
}

// The scene pixel a trace texel stands for (half resolution: the top left one of its four).
ivec2 full_of(ivec2 p) { return min(p * 2, ivec2(f.size.xy) - 1); }

float noise(ivec2 p, float n) {   // interleaved gradient noise (Jimenez 2014), moved every frame
    vec2 q = vec2(p) + 5.588238 * mod(n, 64.0);
    return fract(52.9829189 * fract(dot(q, vec2(0.06711056, 0.00583715))));
}
