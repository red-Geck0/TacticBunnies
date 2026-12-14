#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_samplerless_texture_functions : require
// Last frame's window position minus this frame's, in render pixels, as dlaa_mv.comp writes it, where this surface is
// the one in the scene's depth (hidden ones, and the holes of cut-out ones, are not).
layout(binding = 0) uniform texture2D depth_tex;
layout(push_constant) uniform P { vec4 now[3], was[3]; uint64_t at, at_was; vec2 depth; uint size; } pc;   // depth = x + y / w
layout(location = 0) in vec3 now;
layout(location = 1) in vec3 was;
layout(location = 0) out vec2 mv;

void main() {
    float w = pc.depth.y / (texelFetch(depth_tex, ivec2(gl_FragCoord.xy), 0).r - pc.depth.x);
    if (!(abs(w - now.z) < 0.003 * now.z) || was.z <= 1e-6) discard;
    mv = was.xy / was.z - now.xy / now.z;
}
