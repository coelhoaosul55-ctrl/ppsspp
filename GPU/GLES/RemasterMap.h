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

// Reads the ground map files of Star Wars Battlefront: Elite Squadron (and mods of them), so the
// remaster effects know the whole scenery up front and can tell it apart from sky, HUD and models.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "Common/File/Path.h"

struct RemasterMapTexture {
	int width = 0;
	int height = 0;
	std::vector<uint8_t> rgba;
};

// Triangles sharing a texture, as a list of x, y, z, u, v.
struct RemasterMapBatch {
	int texture = -1;
	bool alphaTest = false;
	std::vector<float> vertices;
};

struct RemasterMap {
	std::string name;
	bool fromDisc = false;
	std::vector<RemasterMapBatch> batches;
	std::vector<RemasterMapTexture> textures;
	// Hashes of every two consecutive vertices of the raw scenery data.
	std::unordered_set<uint64_t> keys;

	// Bounds of the level, without far away backdrop pieces.
	float lo[3]{};
	float hi[3]{};
	// Height of the highest thing over each unit of ground, from lo (the game's up is -Y).
	std::vector<float> roofs;
	int roofWidth = 0;
	int roofDepth = 0;

	// Is this PSP vertex (float position last) within the level?
	bool Inside(const void *vertex, int stride) const;

	bool Matches(const void *vertices, int stride, int vertexCount) const;
};

// Called for every file the game opens, to notice which level it is loading. Level files opened from
// the disc are read from there, so nothing has to be copied to the memory stick.
void RemasterNoteOpen(const char *path);

bool ParseRemasterMap(const std::vector<uint8_t> &file, RemasterMap *map);
