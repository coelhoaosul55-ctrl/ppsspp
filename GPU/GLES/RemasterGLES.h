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
