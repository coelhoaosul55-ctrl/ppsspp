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

// Experimental "remaster" effects for the OpenGL ES backend: ambient occlusion, screen-space
// contact shadows and distance blur, applied between the 3D scene and the HUD.
#pragma once

#include "Common/GPU/thin3d.h"

class FramebufferManagerCommon;

class RemasterGLES {
public:
	// Called at the start of every flush.
	void OnFlush(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	// Strength of the environment reflection for the draw being flushed, and camera-space "up".
	void ReflectionUniform(float out[4]) const;
	void DeviceLost();

private:
	bool Apply(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	bool CreateObjects(Draw::DrawContext *draw);

	int sceneDraws_ = 0;
	float proj_[16]{};
	float view_[12]{ 1,0,0, 0,1,0, 0,0,1, 0,0,0 };
	float zCenter_ = 32767.0f;
	float zScale_ = -32767.0f;

	Draw::Pipeline *occlusion_ = nullptr;
	Draw::Pipeline *composite_ = nullptr;
	Draw::SamplerState *nearest_ = nullptr;
	Draw::Framebuffer *copy_ = nullptr;
	Draw::Framebuffer *mask_ = nullptr;
	int width_ = 0;
	int height_ = 0;
	bool failed_ = false;
};
