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
// and the models standing in it, glossy armor, and distance blur between the 3D scene and the HUD.
#pragma once

#include <memory>
#include <vector>

#include "Common/GPU/thin3d.h"
#include "Common/GPU/OpenGL/GLRenderManager.h"
#include "GPU/GLES/RemasterMap.h"

class FramebufferManagerCommon;
struct LinkedShader;

class RemasterGLES {
public:
	// Called at the start of every flush, before anything is bound. verts is the raw PSP vertex data.
	void OnFlush(Draw::DrawContext *draw, FramebufferManagerCommon *fbman, const void *verts, int stride, int vertexCount);
	// Sets the per-draw uniforms of the shader that is about to draw.
	void ApplyUniforms(Draw::DrawContext *draw, GLRenderManager *render, LinkedShader *program);
	void DeviceLost();

private:
	enum class Receiver { NONE, SCENERY, MODEL };

	void LoadMaps();
	void UpdateShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	bool BakeShadowMap(Draw::DrawContext *draw, const RemasterMap &map);
	bool ApplyBlur(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	bool CreateObjects(Draw::DrawContext *draw);
	void SunDirection(float out[3]) const;

	int sceneDraws_ = 0;
	float proj_[16]{};
	float view_[12]{ 1,0,0, 0,1,0, 0,0,1, 0,0,0 };
	float zCenter_ = 32767.0f;
	float zScale_ = -32767.0f;

	bool mapsLoaded_ = false;
	std::vector<std::unique_ptr<RemasterMap>> maps_;
	std::vector<int> matches_;
	int activeMap_ = -1;
	Receiver receiver_ = Receiver::NONE;

	// World position to shadow map texture coordinates and depth, column major.
	float lightMatrix_[16]{};
	float shadowRange_ = 1.0f;
	int bakedMap_ = -1;
	int bakedAzimuth_ = 0;
	int bakedElevation_ = 0;
	int bakedSize_ = 0;

	Draw::Pipeline *caster_ = nullptr;
	Draw::Pipeline *blur_ = nullptr;
	Draw::SamplerState *nearest_ = nullptr;
	Draw::SamplerState *repeat_ = nullptr;
	Draw::Framebuffer *shadow_ = nullptr;
	Draw::Framebuffer *copy_ = nullptr;
	int width_ = 0;
	int height_ = 0;
	bool failed_ = false;
};
