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
// lights from shots and explosions, and distance blur between the 3D scene and the HUD.
// Games without level files get sun shadows from what they draw, and the distance blur.
#pragma once

#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <vector>

#include "Common/GPU/thin3d.h"
#include "Common/GPU/OpenGL/GLRenderManager.h"
#include "GPU/ge_constants.h"
#include "GPU/GLES/RemasterMap.h"

class FramebufferManagerCommon;
struct VirtualFramebuffer;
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
	// The picture to show instead of the game's while a scene change is wiped, or null.
	Draw::Framebuffer *Transition(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	// Takes the triangles of a model that is being drawn. positions points at the first vertex's position.
	// uvs and texture are only given for cut-out draws, and may be null.
	void AddCaster(GEPrimitiveType prim, const u8 *positions, const u8 *uvs, int stride, const u16 *indices, int count, GLRTexture *texture);

private:
	enum class Receiver { NONE, SCENERY, MODEL };
	// A bright effect seen in the scene, in world space.
	struct Glow {
		float pos[3];
		float color[3];
		float weight;
		int missed;  // Frames since its effect was last there.
	};

	// Level files are named for the planet plus GR (ground), IN (inside a ship) or SP (space).
	bool ActiveMapIs(const char *suffix) const;
	// Consecutive live caster vertices that share a cut-out texture, or none.
	// Vertices of one of the live shadow maps drawn in one go.
	struct CasterRange {
		size_t first, end;
		GLRTexture *texture;
		float alphaRef;
	};
	struct CasterBatch {
		size_t first;  // In vertices.
		GLRTexture *texture;
		float alphaRef;
		bool moves;    // Something going its own way, such as traffic.
	};

	void LoadMaps();
	void OnGenericDraw(bool identityView);
	void AddLiveCaster(GEPrimitiveType prim, const u8 *positions, const u8 *uvs, int stride, const u16 *indices, int count, GLRTexture *texture);
	bool ApplyLiveShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	// Sizes the screen copy to the render target, and returns the part of it in use.
	bool PrepareCopy(Draw::DrawContext *draw, VirtualFramebuffer *vfb, int *w, int *h, float *scale);
	void LoadDiscMaps();
	void UpdateShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	bool BakeShadowMap(Draw::DrawContext *draw, const RemasterMap &map);
	bool ApplyBlur(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	// Motes drifting in the air around the camera, hidden by whatever is in front of them.
	bool ApplyDust(Draw::DrawContext *draw, FramebufferManagerCommon *fbman, bool copied);
	void RememberViewport();
	bool PrepareWipe(Draw::DrawContext *draw, int w, int h);
	Draw::Pipeline *wipe_ = nullptr;
	Draw::Framebuffer *held_ = nullptr;  // The last picture of the scene being left.
	Draw::Framebuffer *out_ = nullptr;
	int wipeWidth_ = 0, wipeHeight_ = 0;
	float wipeAt_ = 1.0f;  // How far the wipe is, 1 when there is none.
	double wipeTime_ = 0.0;
	int wipeStyle_ = 0, wipeWay_ = 0;
	bool shadeDrawn_ = false;  // The battle was darkened in the frame being drawn.
	bool menuDrawn_ = false, wasMenu_ = false;  // The scoreboard is up, or was and one has not played since.
	bool hudDrawn_ = false;  // The score bar of someone playing.
	bool areaDrawn_ = false;  // The screen where one picks the area to start in.
	double areaTime_ = 0.0, boardTime_ = 0.0;  // When that screen and the scoreboard were last shown.
	u32 shownAddress_ = 0;  // The game buffer shown last.
	double groundUntil_ = 0.0;
	double spaceUntil_ = 0.0;
	double boardedTime_ = 0.0;
	void UpdateRoll();
	bool ApplyRoll(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	float bank_ = 0.0f;  // The view's roll now, in radians.
	float rollFocus_[3]{};
	double rollTime_ = 0.0, focusTime_ = 0.0;
	float strafe_ = 0.0f;  // The player's sideways speed, smoothed.
	bool onFoot_ = false;
	// Is the level still on screen? The last one stays chosen after going back to the menus.
	bool LevelInView() const;
	// Are particles in order? On the ground and inside ships only.
	bool AirAround() const;
	// Does it snow here? Only outdoors on Hoth.
	bool Snowing() const;
	// What settles on characters and vehicles here: 0 nothing, 1 snow, 2 dust.
	int SkinKind() const;
	void CreateNoise(Draw::DrawContext *draw);
	void ApplySkin(Draw::DrawContext *draw, GLRenderManager *render, LinkedShader *program);
	// Finds the highest solid surface over every spot of the level, so snow stays out from under roofs.
	bool Sheltered(const float *position) const;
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
	// Where model shadows come from: the sun, or a slant of their own indoors.
	float modelSun_[3]{};
	double modelSunTime_ = 0.0;
	bool indoors_ = false;
	void AimModelShadows(float right[3], float up[3], float sun[3]);
	std::vector<Glow> lights_;  // Lighting this frame, carried over and smoothed between frames.
	std::unordered_set<uint64_t> wide_, wideNext_;  // Ground cells under vehicles: last frame, this one.
	// One model draw, followed from frame to frame so that its shadow can fade in and out.
	struct Piece {
		uint32_t key;     // What is being drawn: alike for the same mesh.
		float center[3];
		size_t first, end;  // Its floats in casters_.
		float shown;      // 0 to 1.
		uint32_t texture;  // The pieces of one vehicle share it.
		bool large;        // Too big to be part of a person.
		bool walker;       // Part of something tall made of several large pieces.
		float held;        // Seconds since the game last drew it, while its shadow is being kept.
		float seenFrom[3];  // Where the player was when it was last drawn.
		std::vector<float> triangles;  // Kept once the frame is over.
	};
	std::vector<Piece> pieces_;   // Drawn in this frame.
	std::vector<Piece> tracked_;  // Casting since the last one, including those fading away.
	double fadeTime_ = 0.0;
	void FadePieces(const std::vector<float> &casters);
	void MarkWalkers();
	bool OnScreen(const float *position) const;
	std::vector<float> casters_;  // Model triangles of this frame: x, y, z, u, v.
	// Kept between frames so that their memory is reused.
	std::vector<float> frameCasters_, nearCasters_, wideCasters_, solid_, scratch_;
	Draw::Framebuffer *modelShadow_ = nullptr;
	Draw::Framebuffer *farShadow_ = nullptr;  // Live shadows only: the wider, softer box.
	float modelMatrix_[16]{};
	float modelRange_ = 1.0f;
	bool modelShadowValid_ = false;
	bool mapsLoaded_ = false;
	std::vector<std::unique_ptr<RemasterMap>> maps_;
	std::vector<int> matches_;
	int discVersion_ = 0;
	int activeMap_ = -1;
	int levelFlip_ = 0;  // The last frame in which geometry of the level file was drawn.
	int spaceFlip_ = -1000;  // The last frame in which geometry of a space level was drawn.
	Receiver receiver_ = Receiver::NONE;

	// World position to shadow map texture coordinates and depth, column major.
	float lightMatrix_[16]{};
	float shadowRange_ = 1.0f;
	// The levels whose sun shadow is already baked, such as the ground, an interior and space.
	struct BakedShadow {
		const RemasterMap *map;
		Draw::Framebuffer *buffer;
		float matrix[16];
		float range;
		uint32_t used;
	};
	BakedShadow baked_[3]{};
	uint32_t bakedUses_ = 0;
	int bakedMap_ = -1;

	// No level files and no Battlefront engine: shadows come from the game's own draws, in camera space.
	bool generic_ = false;
	bool liveCaster_ = false;  // The draw being flushed casts a shadow.
	std::vector<CasterBatch> casterBatches_, frameBatches_;
	// Kept from one frame to the next, so as not to reserve memory in every one.
	std::vector<size_t> casterOrder_;
	std::vector<CasterRange> casterRanges_[2];
	float gameSun_[3]{};       // Toward the game's brightest directional light.
	float liveSun_[3]{ -0.5f, 0.7f, 0.5f };  // The sun the live shadows last used, in camera space.
	// A driving game: how the camera goes through the world.
	void UpdateDriving();
	// The wide shadow map as it was last drawn, to be looked into from later frames.
	bool farValid_ = false;
	float farLight_[16]{};
	float farView_[12]{};
	double farCamera_[3]{};
	double farTime_ = 0.0;
	float farDepth_ = 1.0f;
	std::vector<uint64_t> movers_, moversNow_;  // Models that move by themselves, sorted.
	float boxAnchor_[3]{};  // The middle of the model shadows' box, in the world.
	float player_[3]{};     // Where the player's model was last found, in the world.
	bool havePlayer_ = false;
	void FindPlayer();
	struct Seen {
		float p[3];
	};
	std::vector<std::pair<uint64_t, Seen>> seenNow_, seenBefore_;  // Still things, in camera space.
	std::vector<float> moves_[3];
	float reach_ = 1.0f;  // How much of the live shadows' full reach is in use.
	bool driving_ = false;
	// One still draw that casts, noted so that it can be kept when the game leaves it out.
	struct LiveDraw {
		uint64_t key;        // The same mesh again.
		size_t first, end;   // Its vertices in the casters.
		GLRTexture *texture;
		float alphaRef;
		float center[3];     // In camera space.
		double world[3];     // In the world, as far as driving knows it.
	};
	std::vector<LiveDraw> liveDraws_, lastDraws_;
	struct KeptDraw {
		uint64_t key;
		double center[3], seenFrom[3], time;
		GLRTexture *texture;
		float alphaRef;
		std::vector<float> triangles;  // x, y, z from where it was seen, and u, v.
	};
	std::vector<KeptDraw> kept_;
	size_t keptTriangles_ = 0;  // How many of this frame's casters are kept ones.
	float lastView_[12]{};
	double lastTravel_[3]{};
	void KeepShadows();
	bool ApplyGrass(Draw::DrawContext *draw, FramebufferManagerCommon *fbman);
	Draw::Pipeline *grass_ = nullptr;
	Draw::Buffer *grassBuffer_ = nullptr;
	float road_ = 0.0f;  // The height of the road under the car, in camera space.
	bool haveRoad_ = false;
	// The box around the player's car in camera space: this frame's as it is drawn, and the last one's.
	float carLowNow_[3]{ 1000.0f, 1000.0f, 1000.0f }, carHighNow_[3]{ -1000.0f, -1000.0f, -1000.0f };
	float carLow_[3]{ 1000.0f, 1000.0f, 1000.0f }, carHigh_[3]{ -1000.0f, -1000.0f, -1000.0f };
	float viewBefore_[12]{};
	double travel_[3]{};  // The camera's way through the world, added up.
	double driveTime_ = 0.0;
	float speed_ = 0.0f, turn_ = 0.0f;
	float lastMove_[3]{};
	int lostFrames_ = 0;
	float worldSun_[3]{};
	bool haveWorldSun_ = false;
	bool gameSunInCamera_ = false;  // Whether that is in camera space rather than world space.
	int gameSunWeight_ = 0;    // Its brightness, among the lights seen this frame.
	bool haveGameSun_ = false;
	float vpXScale_ = 240.0f, vpYScale_ = -136.0f, vpXCenter_ = 2048.0f, vpYCenter_ = 2048.0f;
	float offsetX_ = 1808.0f, offsetY_ = 1912.0f;

	Draw::Pipeline *caster_ = nullptr;
	Draw::Pipeline *dust_ = nullptr;
	Draw::Pipeline *roll_ = nullptr;
	Draw::SamplerState *linear_ = nullptr;
	const RemasterMap *roofMap_ = nullptr;  // The level whose roofs are looked up.
	// Lowest point of the models over each spot of ground, from the last frame: where their feet are.
	std::unordered_map<uint64_t, float> feet_;
	float modelCenter_[3]{};                // World position of the model being drawn.
	Draw::Texture *noise_ = nullptr;  // Lattice values for the snow and sand patterns.
	Draw::Pipeline *ground_ = nullptr;  // Darkens what the live shadow map hides from the sun.
	Draw::Pipeline *erase_ = nullptr;  // Fills a shadow map with the far depth.
	Draw::Pipeline *blur_ = nullptr;
	Draw::SamplerState *nearest_ = nullptr;
	Draw::SamplerState *repeat_ = nullptr;
	Draw::Framebuffer *shadow_ = nullptr;  // One of baked_.
	Draw::Framebuffer *copy_ = nullptr;
	int width_ = 0;
	int height_ = 0;
	bool failed_ = false;
};
