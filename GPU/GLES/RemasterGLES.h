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

// Experimental "remaster" effects for the OpenGL ES backend: sun light and sun shadows on the scenery
// and the models standing in it, texture relief,
// lights from shots and explosions, glossy armor, and distance blur between the 3D scene and the HUD.
#pragma once

#include <memory>
#include <vector>

#include "Common/GPU/thin3d.h"
#include "Common/GPU/OpenGL/GLRenderManager.h"
#include "GPU/ge_constants.h"
#include "GPU/GLES/RemasterMap.h"

class FramebufferManagerCommon;
struct LinkedShader;

class RemasterGLES {
public:
	static constexpr int MAX_LIGHTS = 4;

	// Called at the start of every flush, before anything is bound. verts is the raw PSP vertex data.
	void OnFlush(Draw::DrawContext *draw, FramebufferManagerCommon *fbman, const void *verts, int stride, int vertexCount);
	// Sets the per-draw uniforms of the shader that is about to draw.
	void ApplyUniforms(Draw::DrawContext *draw, GLRenderManager *render, LinkedShader *program);
	void DeviceLost();
	// Character and vehicle shadows need this draw's vertices decoded in normal memory.
	bool WantsCaster() const;
	// Takes the triangles of a model that is being drawn. positions points at the first vertex's position.
	void AddCaster(GEPrimitiveType prim, const u8 *positions, int stride, const u16 *indices, int count);

private:
	enum class Receiver { NONE, SCENERY, MODEL };
	// A bright effect seen in the scene, in world space.
	struct Glow {
		float pos[3];
		float color[3];
		float weight;
	};

	// One draw of a model, in world space.
	struct Caster {
		uint64_t mesh;    // The same for every frame the same mesh is drawn.
		float center[3];
		float radius;
		std::vector<float> vertices;  // x, y, z, u, v.
		int age;          // Frames since the game last drew it.
	};

	// Level files are named for the planet plus GR (ground), IN (inside a ship) or SP (space).
	bool ActiveMapIs(const char *suffix) const;
	void RememberCasters();
	void LoadMaps();
	void LoadDiscMaps();
	void UpdateShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	bool BakeShadowMap(Draw::DrawContext *draw, const RemasterMap &map);
	bool ApplyBlur(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	bool CreateObjects(Draw::DrawContext *draw);
	void SunDirection(float out[3]) const;
	void AddGlows(const uint8_t *verts, int vertexCount);
	void SelectLights();
	void BakeModelShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	void SetLightView(const float lo[3], const float hi[3], const float *const axes[3], float out[16]) const;
	void EraseShadowMap(Draw::DrawContext *draw);
	void SunAxes(float right[3], float up[3], float sun[3]) const;

	int sceneDraws_ = 0;
	float proj_[16]{};
	float view_[12]{ 1,0,0, 0,1,0, 0,0,1, 0,0,0 };
	float zCenter_ = 32767.0f;
	float zScale_ = -32767.0f;

	std::vector<Glow> glows_;   // Collected during this frame.
	std::vector<Glow> lights_;  // Lighting this frame, carried over and smoothed between frames.
	std::vector<Caster> casters_;     // Models drawn this frame.
	std::vector<Caster> remembered_;  // Vehicles that left the view and still cast their shadow.
	size_t casterFloats_ = 0;
	Draw::Framebuffer *modelShadow_ = nullptr;
	float modelMatrix_[16]{};
	float modelRange_ = 1.0f;
	bool modelShadowValid_ = false;
	bool mapsLoaded_ = false;
	std::vector<std::unique_ptr<RemasterMap>> maps_;
	std::vector<int> matches_;
	int discVersion_ = 0;
	int activeMap_ = -1;
	Receiver receiver_ = Receiver::NONE;

	// World position to shadow map texture coordinates and depth, column major.
	float lightMatrix_[16]{};
	float shadowRange_ = 1.0f;
	int bakedMap_ = -1;

	Draw::Pipeline *caster_ = nullptr;
	Draw::Pipeline *erase_ = nullptr;  // Fills a shadow map with the far depth.
	Draw::Pipeline *blur_ = nullptr;
	Draw::SamplerState *nearest_ = nullptr;
	Draw::SamplerState *repeat_ = nullptr;
	Draw::Framebuffer *shadow_ = nullptr;
	Draw::Framebuffer *copy_ = nullptr;
	int width_ = 0;
	int height_ = 0;
	bool failed_ = false;
};
