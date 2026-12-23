#version 450
// FSR 1 RCAS (robust contrast-adaptive sharpening) after EASU, at output size.
// AMD FidelityFX FSR 1.0 (MIT): ffx_a.h / ffx_fsr1.h, fetched by tools/fetch_deps.sh.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform sampler s_samplers[];
layout(set = 1, binding = 0) uniform texture2D s_src;

layout(push_constant) uniform push_block {
  uvec4 p_con0, p_con1, p_con2, p_con3;   // p_con0: FsrRcasCon
  uint p_sampler;
  float p_sharpness;
};

layout(location = 0) in vec2 i_coord;
layout(location = 0) out vec4 o_color;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"

#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(s_src, p, 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) { }
#include "ffx_fsr1.h"

void main() {
  AF3 c;
  FsrRcasF(c.r, c.g, c.b, AU2(gl_FragCoord.xy), p_con0);
  o_color = vec4(c, 1.0);
}
