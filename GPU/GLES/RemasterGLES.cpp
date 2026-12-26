// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.

#include <cmath>
#include <cstddef>
#include <string>

#include "Common/GPU/OpenGL/GLFeatures.h"
#include "Common/GPU/Shader.h"
#include "Common/Log.h"
#include "Core/Config.h"
#include "GPU/Common/FramebufferManagerCommon.h"
#include "GPU/GLES/RemasterGLES.h"
#include "GPU/GPUState.h"
#include "GPU/ge_constants.h"

namespace {

// Fewer 3D flushes than this is not a game scene (menus, loading screens).
constexpr int MIN_SCENE_DRAWS = 30;

struct RemasterUB {
	float proj[4];   // m0, m5, m8, m9
	float zrow[4];   // m10, m14, m11, m15
	float vpz[4];    // viewport z center, z scale, render width, render height
	float region[4]; // used part of the texture (u, v), texel size (u, v)
	float sun[4];    // view-space direction to the sun
	float flags[4];  // strength of ao, shadows, distance blur
};

const UniformBufferDesc remasterUBDesc{ sizeof(RemasterUB), {
	{ "u_proj", -1, 0, UniformType::FLOAT4, offsetof(RemasterUB, proj) },
	{ "u_zrow", -1, 1, UniformType::FLOAT4, offsetof(RemasterUB, zrow) },
	{ "u_vpz", -1, 2, UniformType::FLOAT4, offsetof(RemasterUB, vpz) },
	{ "u_region", -1, 3, UniformType::FLOAT4, offsetof(RemasterUB, region) },
	{ "u_sun", -1, 4, UniformType::FLOAT4, offsetof(RemasterUB, sun) },
	{ "u_flags", -1, 5, UniformType::FLOAT4, offsetof(RemasterUB, flags) },
} };

const char *const vsSource = R"(
in vec2 a_position;
in vec2 a_texcoord0;
uniform vec4 u_region;
out vec2 v_uv;
void main() {
  v_uv = a_texcoord0 * u_region.xy;
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

const char *const commonSource = R"(
uniform sampler2D s_depth;
uniform vec4 u_proj, u_zrow, u_vpz, u_region, u_sun, u_flags;
in vec2 v_uv;
out vec4 fragColor;

float rawDepth(vec2 uv) { return texture(s_depth, uv).r; }
float viewZ(float d) {
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  return (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
}
vec3 viewPos(vec2 uv, float d) {
  float z = viewZ(d);
  float w = z * u_zrow.z + u_zrow.w;
  vec2 s = uv / u_region.xy;
  vec2 ndc = vec2(s.x * 2.0 - 1.0, 1.0 - s.y * 2.0);
  return vec3((ndc.x * w - u_proj.z * z) / u_proj.x, (ndc.y * w - u_proj.w * z) / u_proj.y, z);
}
vec2 project(vec3 p) {
  float w = p.z * u_zrow.z + u_zrow.w;
  vec2 ndc = vec2(u_proj.x * p.x + u_proj.z * p.z, u_proj.y * p.y + u_proj.w * p.z) / w;
  return vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * u_region.xy;
}
bool isSky(float d) { return d * 65536.0 < 2.0; }
)";

// Pass 1: red = ambient occlusion, green = contact shadow.
const char *const occlusionSource = R"(
void main() {
  float d = rawDepth(v_uv);
  if (isSky(d)) { fragColor = vec4(1.0); return; }
  vec3 P = viewPos(v_uv, d);
  vec3 N = normalize(cross(dFdx(P), dFdy(P)));
  if (dot(N, P) > 0.0) N = -N;
  float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
  float dist = max(-P.z, 0.5);

  float ao = 1.0;
  if (u_flags.x > 0.0) {
    const float R = 1.5;
    float radius = clamp(R * abs(u_proj.x) * 0.5 * u_vpz.z / dist, 4.0, u_vpz.z * 0.05);
    float sum = 0.0;
    for (int k = 0; k < 16; k++) {
      float a = noise * 6.2831853 + float(k) * 2.399963;
      float r = radius * sqrt((float(k) + 0.5) / 16.0);
      vec2 uv = clamp(v_uv + vec2(cos(a), sin(a)) * r * u_region.zw, vec2(0.0), u_region.xy - u_region.zw);
      vec3 v = viewPos(uv, rawDepth(uv)) - P;
      float l2 = dot(v, v);
      sum += clamp(dot(v, N) / sqrt(l2 + 1e-4) - 0.12, 0.0, 1.0) * clamp(1.0 - l2 / (4.0 * R * R), 0.0, 1.0);
    }
    ao = clamp(1.0 - 2.4 * sum / 16.0, 0.35, 1.0);
  }

  float lit = 1.0;
  if (u_flags.y > 0.0 && dist < 35.0) {
    vec3 start = P + N * (0.03 + dist * 0.002);
    for (int i = 0; i < 24; i++) {
      float t = (float(i) + noise) / 24.0;
      vec3 p = start + u_sun.xyz * (0.05 + 2.5 * t);
      vec2 uv = project(p);
      if (uv.x < 0.0 || uv.y < 0.0 || uv.x >= u_region.x || uv.y >= u_region.y) break;
      float sd = rawDepth(uv);
      if (isSky(sd)) continue;
      float behind = viewZ(sd) - p.z;
      if (behind > 0.04 + dist * 0.002 && behind < 0.7) { lit = t; break; }
    }
    lit = lit < 1.0 ? smoothstep(0.6, 1.0, lit) : 1.0;
  }
  // Far silhouettes and the sky dome are not solid objects that should cast on each other.
  lit = mix(lit, 1.0, smoothstep(20.0, 35.0, dist));
  // Grass cards are flat stickers: occluding and shadowing themselves only turns them black.
  // Recognize them as places where the depth keeps jumping in every direction.
  float jumps = 0.0;
  for (int k = 0; k < 12; k++) {
    float a = float(k) * 0.2617994;
    vec2 o = vec2(cos(a), sin(a)) * u_region.zw * u_vpz.w * (k % 2 == 0 ? 0.005 : 0.012);
    float bend = viewZ(rawDepth(v_uv + o)) + viewZ(rawDepth(v_uv - o)) - 2.0 * P.z;
    jumps += step(0.03 + dist * 0.004, abs(bend));
  }
  float foliage = smoothstep(0.25, 0.6, jumps / 12.0);
  ao = mix(ao, 1.0, 0.85 * foliage);
  lit = mix(lit, 1.0, 0.85 * foliage);
  fragColor = vec4(ao, lit, 0.0, 1.0);
}
)";

// Pass 2: smooth the noisy mask along surfaces, apply it, then blur the distance.
const char *const compositeSource = R"(
uniform sampler2D s_color;
uniform sampler2D s_mask;
float blurAmount(float d) { return isSky(d) ? 1.0 : clamp((-viewZ(d) - 35.0) / 140.0, 0.0, 1.0); }
void main() {
  vec4 color = texture(s_color, v_uv);
  float d = rawDepth(v_uv);
  vec3 rgb = color.rgb;
  if (u_flags.z > 0.0) {
    float f = blurAmount(d);
    if (f > 0.02) {
      vec3 sum = rgb;
      float total = 1.0;
      float radius = f * u_flags.z * u_vpz.w / 170.0;
      for (int k = 0; k < 12; k++) {
        float a = float(k) * 2.399963;
        vec2 uv = clamp(v_uv + vec2(cos(a), sin(a)) * radius * sqrt((float(k) + 0.5) / 12.0) * u_region.zw,
                        vec2(0.0), u_region.xy - u_region.zw);
        // Sharp foreground must not bleed into the blurred background.
        float weight = min(1.0, blurAmount(rawDepth(uv)) * 4.0);
        sum += texture(s_color, uv).rgb * weight;
        total += weight;
      }
      rgb = sum / total;
    }
  }
  if (!isSky(d) && (u_flags.x > 0.0 || u_flags.y > 0.0)) {
    float z = viewZ(d);
    vec2 sum = vec2(0.0);
    float total = 0.0;
    for (int x = -2; x < 2; x++) {
      for (int y = -2; y < 2; y++) {
        vec2 uv = clamp(v_uv + (vec2(x, y) + 0.5) * u_region.zw, vec2(0.0), u_region.xy - u_region.zw);
        float weight = 1.0 / (1.0 + 40.0 * abs(viewZ(rawDepth(uv)) - z) / max(-z, 1.0));
        sum += texture(s_mask, uv).rg * weight;
        total += weight;
      }
    }
    sum /= total;
    // Far away the scene is mostly fog, which should not get darker.
    float nearness = clamp(1.0 - (-z - 40.0) / 80.0, 0.0, 1.0);
    float ao = max(1.0 - (1.0 - sum.x) * u_flags.x, 0.0);
    float shadow = max(1.0 - 0.28 * (1.0 - sum.y) * u_flags.y, 0.0);
    rgb *= mix(1.0, ao * shadow, nearness);
  }
  fragColor = vec4(rgb, color.a);
}
)";

bool IsIdentityView(const float *m) {
	static const float identity[12] = { 1,0,0, 0,1,0, 0,0,1, 0,0,0 };
	for (int i = 0; i < 12; i++) {
		if (std::fabs(m[i] - identity[i]) > 0.001f)
			return false;
	}
	return true;
}

}  // namespace

bool RemasterGLES::CreateObjects(Draw::DrawContext *draw) {
	using namespace Draw;
	const std::string header = gl_extensions.IsGLES ?
		"#version 300 es\nprecision highp float;\nprecision highp sampler2D;\n" : "#version 330\n";

	auto compile = [&](ShaderStage stage, const std::string &source, const char *tag) {
		const std::string code = header + source;
		return draw->CreateShaderModule(stage, GLSL_3xx, (const uint8_t *)code.c_str(), code.size(), tag);
	};
	ShaderModule *vs = compile(ShaderStage::Vertex, vsSource, "remaster_vs");
	ShaderModule *fsOcclusion = compile(ShaderStage::Fragment, std::string(commonSource) + occlusionSource, "remaster_occlusion");
	ShaderModule *fsComposite = compile(ShaderStage::Fragment, std::string(commonSource) + compositeSource, "remaster_composite");
	if (!vs || !fsOcclusion || !fsComposite) {
		ERROR_LOG(Log::G3D, "Remaster: shader compilation failed");
		return false;
	}

	static const InputLayoutDesc layoutDesc = { 16, {
		{ SEM_POSITION, DataFormat::R32G32_FLOAT, 0 },
		{ SEM_TEXCOORD0, DataFormat::R32G32_FLOAT, 8 },
	} };
	InputLayout *layout = draw->CreateInputLayout(layoutDesc);
	BlendState *blend = draw->CreateBlendState({ false, 0xF });
	DepthStencilState *depthStencil = draw->CreateDepthStencilState(DepthStencilStateDesc{});
	RasterState *raster = draw->CreateRasterState({});

	static const SamplerDef occlusionSamplers[] = { { 0, "s_depth" } };
	static const SamplerDef compositeSamplers[] = { { 0, "s_depth" }, { 1, "s_color" }, { 2, "s_mask" } };
	PipelineDesc desc1{ Primitive::TRIANGLE_LIST, { vs, fsOcclusion }, layout, depthStencil, blend, raster, &remasterUBDesc, occlusionSamplers };
	PipelineDesc desc2{ Primitive::TRIANGLE_LIST, { vs, fsComposite }, layout, depthStencil, blend, raster, &remasterUBDesc, compositeSamplers };
	occlusion_ = draw->CreateGraphicsPipeline(desc1, "remaster_occlusion");
	composite_ = draw->CreateGraphicsPipeline(desc2, "remaster_composite");

	SamplerStateDesc sampler{};
	sampler.magFilter = TextureFilter::NEAREST;
	sampler.minFilter = TextureFilter::NEAREST;
	sampler.wrapU = TextureAddressMode::CLAMP_TO_EDGE;
	sampler.wrapV = TextureAddressMode::CLAMP_TO_EDGE;
	nearest_ = draw->CreateSamplerState(sampler);

	// The pipelines keep what they need.
	vs->Release();
	fsOcclusion->Release();
	fsComposite->Release();
	layout->Release();
	blend->Release();
	depthStencil->Release();
	raster->Release();
	return occlusion_ && composite_ && nearest_;
}

void RemasterGLES::DeviceLost() {
	if (occlusion_) { occlusion_->Release(); occlusion_ = nullptr; }
	if (composite_) { composite_->Release(); composite_ = nullptr; }
	if (nearest_) { nearest_->Release(); nearest_ = nullptr; }
	if (copy_) { copy_->Release(); copy_ = nullptr; }
	if (mask_) { mask_->Release(); mask_ = nullptr; }
	width_ = height_ = 0;
	failed_ = false;
}

void RemasterGLES::ReflectionUniform(float out[4]) const {
	out[0] = out[1] = out[2] = out[3] = 0.0f;
	// Characters and vehicles: lit, indexed models that the game has already placed in camera space.
	if (g_Config.iRemasterReflection <= 0 || g_Config.bRemasterCompare || gstate.isModeThrough() || !gstate.isLightingEnabled())
		return;
	if (!(gstate.vertType & GE_VTYPE_IDX_MASK) || !IsIdentityView(gstate.viewMatrix))
		return;
	// World up is -Y in this game; rotate it into camera space with the main camera.
	out[0] = -view_[3];
	out[1] = -view_[4];
	out[2] = -view_[5];
	out[3] = 0.6f * g_Config.iRemasterReflection * 0.01f;
}

void RemasterGLES::OnFlush(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	const bool screenEffects = g_Config.iRemasterAO > 0 || g_Config.iRemasterShadows > 0 || g_Config.iRemasterDOF > 0;
	const bool enabled = screenEffects || g_Config.iRemasterReflection > 0;
	if (!enabled || gstate.isModeClear())
		return;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	// The game also draws into small off-screen buffers (portraits, map). Only the screen counts.
	if (!vfb || vfb->width < 400)
		return;
	if (!gstate.isModeThrough()) {
		// Remember the main camera and projection.
		if (!IsIdentityView(gstate.viewMatrix) && gstate.projMatrix[11] != 0.0f) {
			sceneDraws_++;
			memcpy(view_, gstate.viewMatrix, sizeof(view_));
			memcpy(proj_, gstate.projMatrix, sizeof(proj_));
			zCenter_ = getFloat24(gstate.viewportzcenter);
			zScale_ = getFloat24(gstate.viewportzscale);
		}
		return;
	}
	// First 2D draw over the finished scene: the HUD starts here.
	if (sceneDraws_ >= MIN_SCENE_DRAWS) {
		if (screenEffects && !g_Config.bRemasterCompare)
			Apply(draw, fbman);
		sceneDraws_ = 0;
	}
}

bool RemasterGLES::Apply(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	// Depth textures need GLES 3.
	if (failed_ || (gl_extensions.IsGLES && !gl_extensions.GLES3))
		return false;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (!vfb || !vfb->fbo || zScale_ == 0.0f)
		return false;
	if (!occlusion_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}

	int w, h;
	draw->GetFramebufferDimensions(vfb->fbo, &w, &h);
	if (w != width_ || h != height_) {
		if (copy_) copy_->Release();
		if (mask_) mask_->Release();
		copy_ = draw->CreateFramebuffer({ w, h, 1, 1, 0, true, "remaster_copy" });
		mask_ = draw->CreateFramebuffer({ w, h, 1, 1, 0, false, "remaster_mask" });
		width_ = w;
		height_ = h;
	}
	if (!copy_ || !mask_)
		return false;

	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_color");
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::DEPTH_BIT, FB_BLIT_NEAREST, "remaster_depth");

	const float scale = (float)vfb->renderWidth / (float)vfb->bufferWidth;
	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);

	RemasterUB ub{};
	ub.proj[0] = proj_[0]; ub.proj[1] = proj_[5]; ub.proj[2] = proj_[8]; ub.proj[3] = proj_[9];
	ub.zrow[0] = proj_[10]; ub.zrow[1] = proj_[14]; ub.zrow[2] = proj_[11]; ub.zrow[3] = proj_[15];
	ub.vpz[0] = zCenter_; ub.vpz[1] = zScale_; ub.vpz[2] = regionW; ub.vpz[3] = regionH;
	ub.region[0] = regionW / w; ub.region[1] = regionH / h; ub.region[2] = 1.0f / w; ub.region[3] = 1.0f / h;
	// Sun 48 degrees above the horizon (world up is -Y), rotated into camera space.
	const float world[3] = { -0.473f, -0.743f, -0.473f };
	for (int i = 0; i < 3; i++)
		ub.sun[i] = world[0] * view_[i] + world[1] * view_[3 + i] + world[2] * view_[6 + i];
	ub.flags[0] = g_Config.iRemasterAO * 0.01f;
	ub.flags[1] = g_Config.iRemasterShadows * 0.01f;
	ub.flags[2] = g_Config.iRemasterDOF * 0.01f;

	// One triangle covering the used part of the buffer.
	static const float triangle[] = {
		-1.0f, -1.0f, 0.0f, 0.0f,
		 3.0f, -1.0f, 2.0f, 0.0f,
		-1.0f,  3.0f, 0.0f, 2.0f,
	};
	Viewport viewport{ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f };

	auto pass = [&](Framebuffer *target, Pipeline *pipeline, const char *tag) {
		draw->BindFramebufferAsRenderTarget(target, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, tag);
		draw->SetViewport(viewport);
		draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
		draw->BindPipeline(pipeline);
		draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
		SamplerState *samplers[3] = { nearest_, nearest_, nearest_ };
		draw->BindSamplerStates(0, 3, samplers);
		draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	};

	pass(mask_, occlusion_, "remaster_occlusion");
	draw->DrawUP(triangle, 3);

	pass(vfb->fbo, composite_, "remaster_composite");
	draw->BindFramebufferAsTexture(copy_, 1, Aspect::COLOR_BIT, 0);
	draw->BindFramebufferAsTexture(mask_, 2, Aspect::COLOR_BIT, 0);
	draw->DrawUP(triangle, 3);

	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}
