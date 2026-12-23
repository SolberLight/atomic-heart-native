#version 450
// FSR 1 EASU (edge-adaptive spatial upsampling) as a fullscreen pass of the present path.
// AMD FidelityFX FSR 1.0 (MIT): ffx_a.h / ffx_fsr1.h, fetched by tools/fetch_deps.sh.
// Bindings follow DXVK 2.7.1's built-in shaders: sampler heap at set 0, the source image at set 1.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform sampler s_samplers[];
layout(set = 1, binding = 0) uniform texture2D s_src;

layout(push_constant) uniform push_block {
  uvec4 p_con0, p_con1, p_con2, p_con3;   // FsrEasuCon
  uint p_sampler;                          // linear clamp sampler (heap index)
  float p_sharpness;
};

layout(location = 0) in vec2 i_coord;
layout(location = 0) out vec4 o_color;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"

#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return textureGather(sampler2D(s_src, s_samplers[p_sampler]), p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(sampler2D(s_src, s_samplers[p_sampler]), p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(sampler2D(s_src, s_samplers[p_sampler]), p, 2); }
#include "ffx_fsr1.h"

void main() {
  AF3 c;
  FsrEasuF(c, AU2(gl_FragCoord.xy), p_con0, p_con1, p_con2, p_con3);
  o_color = vec4(c, 1.0);
}
