// Upscaling of the game picture to the screen (launcher: RENDER RESOLUTION, UPSCALER), shared by both renderers.
// The game renders at its resolution; the last pass draws the picture onto the screen with
//   - bilinear filtering (as before),
//   - SGSR 1 (Snapdragon Game Super Resolution 1, Qualcomm, BSD-3-Clause): one pass, 12 taps, Lanczos-like scaling with
//     adaptive sharpening on edges, made for Adreno,
//   - FSR 1 (AMD FidelityFX Super Resolution 1, MIT): EASU (edge adaptive upscaling, a pass at the screen size) and
//     RCAS (robust contrast adaptive sharpening, the pass onto the screen).
// The shaders below are ports of the reference code with texelFetch in place of textureGather (GLSL ES 3.00 has no
// gather): sgsr/v1/include/glsl/sgsr1_shader_mobile.frag (SnapdragonStudios/snapdragon-gsr) and ffx_fsr1.h
// (GPUOpen-Effects/FidelityFX-FSR, 32-bit paths of FsrEasuF and FsrRcasF).
//
// SGSR 1: Copyright (c) 2023-2025, Qualcomm Innovation Center, Inc. All rights reserved. SPDX-License-Identifier:
// BSD-3-Clause. Redistribution and use in source and binary forms, with or without modification, are permitted provided
// that the following conditions are met: 1. Redistributions of source code must retain the above copyright notice, this
// list of conditions and the following disclaimer. 2. Redistributions in binary form must reproduce the above copyright
// notice, this list of conditions and the following disclaimer in the documentation and/or other materials provided with
// the distribution. 3. Neither the name of the copyright holder nor the names of its contributors may be used to endorse
// or promote products derived from this software without specific prior written permission. THIS SOFTWARE IS PROVIDED BY
// THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
// THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
// COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
// BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// FSR 1: Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved. Permission is hereby granted, free of
// charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to
// do so, subject to the following conditions: The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE
// AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
// OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#pragma once
#include <string>

namespace up
{
enum Kind { kBilinear = 0, kSgsr = 1, kFsr = 2 };
inline const char* name(int k) { return k == kSgsr ? "SGSR 1" : k == kFsr ? "FSR 1 (EASU + RCAS)" : "bilinear"; }

// The bodies use: sampler2D t (linear filtering), vec2 uv (texture space, 0..1 over the source), vec4 info, out vec4 o.
// SGSR / EASU: info.xy = the source size in pixels. RCAS: info.xy = the size of its input (= the output).
inline const char* sgsrBody()
{
	return R"(
float upLanczos2(float x) { float wA = x - 4.0; float wB = x * wA - wA; wA *= wA; return wB * wA; }
vec2 upWeightY(float dx, float dy, float c, float stdv)
{
	float x = ((dx * dx) + (dy * dy)) * 0.55 + clamp(abs(c) * stdv, 0.0, 1.0);
	float w = upLanczos2(x);
	return vec2(w, w * c);
}
void main()
{
	vec4 color;
	color.xyz = textureLod(t, uv, 0.0).xyz;
	ivec2 lim = ivec2(info.xy) - 1;
	highp vec2 imgCoord = uv * info.xy + vec2(-0.5, 0.5);
	highp vec2 imgCoordPixel = floor(imgCoord);
	vec2 pl = imgCoord - imgCoordPixel;
	ivec2 p = ivec2(imgCoordPixel);
	// textureGather(component 1) around imgCoordPixel, as (i0,j1) (i1,j1) (i1,j0) (i0,j0)
	#define G(dx, dy) texelFetch(t, clamp(p + ivec2(dx, dy), ivec2(0), lim), 0).y
	vec4 left = vec4(G(-1, 0), G(0, 0), G(0, -1), G(-1, -1));
	float edgeVote = abs(left.z - left.y) + abs(color.y - left.y) + abs(color.y - left.z);
	if (edgeVote > 8.0 / 255.0)
	{
		vec4 right = vec4(G(1, 0), G(2, 0), G(2, -1), G(1, -1));
		vec4 upDown = vec4(G(0, -2), G(1, -2), G(1, 1), G(0, 1));
		float mean = (left.y + left.z + right.x + right.w) * 0.25;
		left = left - vec4(mean);
		right = right - vec4(mean);
		upDown = upDown - vec4(mean);
		color.w = color.y - mean;
		float sum = (((((abs(left.x) + abs(left.y)) + abs(left.z)) + abs(left.w)) + (((abs(right.x) + abs(right.y)) + abs(right.z)) + abs(right.w)))
			+ (((abs(upDown.x) + abs(upDown.y)) + abs(upDown.z)) + abs(upDown.w)));
		float sumMean = 1.014185e+01 / sum;
		float stdv = sumMean * sumMean;
		vec2 aWY = upWeightY(pl.x, pl.y + 1.0, upDown.x, stdv);
		aWY += upWeightY(pl.x - 1.0, pl.y + 1.0, upDown.y, stdv);
		aWY += upWeightY(pl.x - 1.0, pl.y - 2.0, upDown.z, stdv);
		aWY += upWeightY(pl.x, pl.y - 2.0, upDown.w, stdv);
		aWY += upWeightY(pl.x + 1.0, pl.y - 1.0, left.x, stdv);
		aWY += upWeightY(pl.x, pl.y - 1.0, left.y, stdv);
		aWY += upWeightY(pl.x, pl.y, left.z, stdv);
		aWY += upWeightY(pl.x + 1.0, pl.y, left.w, stdv);
		aWY += upWeightY(pl.x - 1.0, pl.y - 1.0, right.x, stdv);
		aWY += upWeightY(pl.x - 2.0, pl.y - 1.0, right.y, stdv);
		aWY += upWeightY(pl.x - 2.0, pl.y, right.z, stdv);
		aWY += upWeightY(pl.x - 1.0, pl.y, right.w, stdv);
		float finalY = aWY.y / aWY.x;
		float maxY = max(max(left.y, left.z), max(right.x, right.w));
		float minY = min(min(left.y, left.z), min(right.x, right.w));
		float deltaY = clamp(2.0 * finalY, minY, maxY) - color.w;   // EdgeSharpness 2
		deltaY = clamp(deltaY, -23.0 / 255.0, 23.0 / 255.0);         // smooth high contrast input
		color.xyz = clamp(color.xyz + deltaY, 0.0, 1.0);
	}
	o = vec4(color.xyz, 1.0);
}
)";
}

inline const char* easuBody()
{
	return R"(
vec3 upTap(ivec2 p, ivec2 lim) { return texelFetch(t, clamp(p, ivec2(0), lim), 0).rgb; }
float upRcp(float x) { return 1.0 / max(x, 1.0 / 32768.0); }
void upSet(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE)
{
	float dc = lD - lC, cb = lC - lB;
	float lenX = upRcp(max(abs(dc), abs(cb)));
	float dirX = lD - lB;
	dir.x += dirX * w;
	lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
	lenX *= lenX;
	len += lenX * w;
	float ec = lE - lC, ca = lC - lA;
	float lenY = upRcp(max(abs(ec), abs(ca)));
	float dirY = lE - lA;
	dir.y += dirY * w;
	lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
	lenY *= lenY;
	len += lenY * w;
}
void upAcc(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c)
{
	vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * (-dir.y) + off.y * dir.x) * len;
	float d2 = min(v.x * v.x + v.y * v.y, clp);
	float wB = 2.0 / 5.0 * d2 - 1.0, wA = lob * d2 - 1.0;
	wB *= wB; wA *= wA;
	wB = 25.0 / 16.0 * wB - (25.0 / 16.0 - 1.0);
	float w = wB * wA;
	aC += c * w; aW += w;
}
float upL(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }
void main()
{
	ivec2 lim = ivec2(info.xy) - 1;
	highp vec2 pp = uv * info.xy - 0.5;
	highp vec2 fp = floor(pp);
	pp -= fp;
	ivec2 f = ivec2(fp);
	//    b c
	//  e f g h
	//  i j k l
	//    n o
	vec3 b = upTap(f + ivec2(0, -1), lim), c = upTap(f + ivec2(1, -1), lim);
	vec3 e = upTap(f + ivec2(-1, 0), lim), F = upTap(f, lim), g = upTap(f + ivec2(1, 0), lim), h = upTap(f + ivec2(2, 0), lim);
	vec3 i = upTap(f + ivec2(-1, 1), lim), j = upTap(f + ivec2(0, 1), lim), k = upTap(f + ivec2(1, 1), lim), l = upTap(f + ivec2(2, 1), lim);
	vec3 n = upTap(f + ivec2(0, 2), lim), O = upTap(f + ivec2(1, 2), lim);
	float bL = upL(b), cL = upL(c), eL = upL(e), fL = upL(F), gL = upL(g), hL = upL(h), iL = upL(i), jL = upL(j), kL = upL(k), lL = upL(l), nL = upL(n), oL = upL(O);
	vec2 dir = vec2(0.0);
	float len = 0.0;
	upSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
	upSet(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
	upSet(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
	upSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);
	vec2 dir2 = dir * dir;
	float dirR = dir2.x + dir2.y;
	bool zro = dirR < 1.0 / 32768.0;
	dirR = zro ? 1.0 : inversesqrt(dirR);
	dir.x = zro ? 1.0 : dir.x;
	dir *= dirR;
	len = len * 0.5;
	len *= len;
	float stretch = (dir.x * dir.x + dir.y * dir.y) * upRcp(max(abs(dir.x), abs(dir.y)));
	vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
	float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
	float clp = upRcp(lob);
	vec3 min4 = min(min(min(F, g), j), k);
	vec3 max4 = max(max(max(F, g), j), k);
	vec3 aC = vec3(0.0);
	float aW = 0.0;
	upAcc(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, b);
	upAcc(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, c);
	upAcc(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, i);
	upAcc(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);
	upAcc(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, F);
	upAcc(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, e);
	upAcc(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);
	upAcc(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, l);
	upAcc(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, h);
	upAcc(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);
	upAcc(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, O);
	upAcc(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, n);
	o = vec4(min(max4, max(min4, aC / aW)), 1.0);
}
)";
}

inline const char* rcasBody()
{
	return R"(
void main()
{
	ivec2 lim = ivec2(info.xy) - 1;
	ivec2 sp = clamp(ivec2(uv * info.xy), ivec2(0), lim);
	//    b
	//  d e f
	//    h
	vec3 b = texelFetch(t, clamp(sp + ivec2(0, -1), ivec2(0), lim), 0).rgb;
	vec3 d = texelFetch(t, clamp(sp + ivec2(-1, 0), ivec2(0), lim), 0).rgb;
	vec3 e = texelFetch(t, sp, 0).rgb;
	vec3 f = texelFetch(t, clamp(sp + ivec2(1, 0), ivec2(0), lim), 0).rgb;
	vec3 h = texelFetch(t, clamp(sp + ivec2(0, 1), ivec2(0), lim), 0).rgb;
	vec3 mn4 = min(min(min(b, d), f), h);
	vec3 mx4 = max(max(max(b, d), f), h);
	vec2 peakC = vec2(1.0, -4.0);
	vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 32768.0));
	vec3 hitMax = (peakC.x - max(mx4, e)) / min(4.0 * mn4 + peakC.y, vec3(-1.0 / 32768.0));
	vec3 lobeRGB = max(-hitMin, hitMax);
	// sharpness 0.2 stops (AMD's default): exp2(-0.2)
	float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * 0.8705506;
	float rcpL = 1.0 / (4.0 * lobe + 1.0);
	o = vec4((lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL, 1.0);
}
)";
}

// GLSL ES 3.00 fragment shader (uniforms t, info; varying uv)
inline std::string glFs(const char* body)
{
	return std::string("#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec4 info;\nout vec4 o;\n") + body;
}
// GLSL 450 fragment shader for the Vulkan blit pipeline (push constants r, l: info = l.zw)
inline std::string vkFs(const char* body)
{
	return std::string("#version 450\nlayout(push_constant) uniform P { vec4 r; vec4 l; };\nlayout(set = 0, binding = 0) uniform sampler2D t;\n"
		"layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\n#define info vec4(l.zw, 0.0, 0.0)\n") + body;
}
}   // namespace up
