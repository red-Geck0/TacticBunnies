#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
// The motion vectors of what moves on its own (runtime/vk_rt.c vk_rt_motion): a draw's triangles at this frame's and at
// last frame's places in the world, taken as they were drawn. A triangle that stood still keeps the camera's motion, and
// so does one that jumped: that is another copy of the same model, drawn in another order.
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Verts { vec4 v[]; };
// world to window pixels times w, and w, of this frame's and last frame's cameras
layout(push_constant) uniform P { vec4 now[3], was[3]; uint64_t at, at_was; vec2 depth; uint size; } pc;
layout(location = 0) out vec3 now;
layout(location = 1) out vec3 was;
const float STILL = 2e-5;   // of the distance: above what the round trip through clip space loses
const float JUMP = 1.5;     // world units a frame

void main() {
    int t = gl_VertexIndex / 3 * 3, k = gl_VertexIndex - t;
    Verts a = Verts(pc.at), b = Verts(pc.at_was);
    vec4 p = vec4(0), q = vec4(0);
    float moved = 0.0;
    for (int i = 0; i < 3; i++) {
        vec4 x = vec4(a.v[t + i].xyz, 1), y = vec4(b.v[t + i].xyz, 1);
        moved = max(moved, distance(x, y));
        if (i == k) p = x, q = y;
    }
    now = vec3(dot(pc.now[0], p), dot(pc.now[1], p), dot(pc.now[2], p));
    was = vec3(dot(pc.was[0], q), dot(pc.was[1], q), dot(pc.was[2], q));
    float w0 = dot(pc.now[2], vec4(a.v[t].xyz, 1));   // the same for the three: the triangle goes or stays whole
    if (!(moved > STILL * abs(w0)) || moved > JUMP) {
        gl_Position = vec4(0, 0, -1, 1);
        return;
    }
    vec2 size = vec2(pc.size & 0xffffu, pc.size >> 16);
    gl_Position = vec4(now.xy / size * 2.0 - now.z, 0.5 * now.z, now.z);
}
