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
#include <algorithm>
#include <cstring>
#include <map>

#include "GPU/GLES/RemasterMap.h"

namespace {

// All reads are bounds checked: the file comes from the user's storage and may be anything.
struct Reader {
	const std::vector<uint8_t> &d;
	bool Has(size_t o, size_t n) const { return o <= d.size() && n <= d.size() - o; }
	uint32_t U32(size_t o) const {
		uint32_t v = 0;
		if (Has(o, 4)) memcpy(&v, &d[o], 4);
		return v;
	}
	uint16_t U16(size_t o) const {
		uint16_t v = 0;
		if (Has(o, 2)) memcpy(&v, &d[o], 2);
		return v;
	}
	bool Tag(size_t o, const char *tag) const { return Has(o, 4) && !memcmp(&d[o], tag, 4); }
	// Returns the offset of the terminating zero.
	size_t Str(size_t o, std::string *out) const {
		size_t e = o;
		while (e < d.size() && d[e])
			e++;
		if (o < d.size())
			out->assign((const char *)&d[o], e - o);
		return e;
	}
};

struct Chunk {
	std::string tag;
	size_t offset;
	size_t size;
};

std::string BaseName(const std::string &path) {
	std::string s = path.substr(path.find_last_of('\\') + 1);
	std::transform(s.begin(), s.end(), s.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
	return s;
}

uint64_t Hash(const uint8_t *p, size_t n) {
	uint64_t h = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 0x100000001b3ULL;
	return h;
}

// A vertex ends with its position. Only positions are compared: the game redraws parts of the ground
// with its own vertex colors, in another format than the file's.
uint64_t PositionKey(const uint8_t *vertices, size_t stride) {
	uint8_t pair[24];
	memcpy(pair, vertices + stride - 12, 12);
	memcpy(pair + 12, vertices + 2 * stride - 12, 12);
	return Hash(pair, sizeof(pair));
}

bool Contains(const std::string &s, std::initializer_list<const char *> parts) {
	for (const char *part : parts) {
		if (s.find(part) != std::string::npos)
			return true;
	}
	return false;
}

// Palettized, swizzled textures stored in the RSCF chunks.
bool DecodeTexture(const Reader &r, size_t chunk, size_t size, RemasterMapTexture *tex, std::string *name) {
	const size_t nameEnd = r.Str(chunk + 28, name);
	*name = BaseName(*name);
	if (name->size() < 4 || name->compare(name->size() - 4, 4, ".tga") != 0)
		return false;
	const size_t h = chunk + ((28 + (nameEnd - chunk - 28) + 1 + 3) & ~(size_t)3);
	const int w = r.U16(h), ht = r.U16(h + 2), kind = r.U16(h + 6) & 15;
	if ((kind != 4 && kind != 5) || w <= 0 || ht <= 0 || w > 1024 || ht > 1024)
		return false;
	const bool bpp4 = kind == 4;
	const size_t paletteSize = (bpp4 ? 16 : 256) * 4;
	const int rowBytes = bpp4 ? w / 2 : w;
	if (size < paletteSize || (rowBytes & 15) || (ht & 7))
		return false;
	const size_t palette = chunk + size - paletteSize;
	const size_t pixels = h + 8;
	if (pixels + (size_t)rowBytes * ht > palette)
		return false;

	tex->width = w;
	tex->height = ht;
	tex->rgba.assign((size_t)w * ht * 4, 0);
	size_t n = pixels;
	for (int by = 0; by < ht / 8; by++) {
		for (int bx = 0; bx < rowBytes / 16; bx++) {
			for (int row = 0; row < 8; row++) {
				for (int c = 0; c < 16; c++) {
					const uint8_t v = r.d[n++];
					const int y = by * 8 + row;
					if (bpp4) {
						for (int k = 0; k < 2; k++) {
							const int index = k ? v >> 4 : v & 15;
							memcpy(&tex->rgba[(y * w + (bx * 16 + c) * 2 + k) * 4], &r.d[palette + index * 4], 4);
						}
					} else {
						memcpy(&tex->rgba[(y * w + bx * 16 + c) * 4], &r.d[palette + v * 4], 4);
					}
				}
			}
		}
	}
	return true;
}

// Levels have scenery out to many times their playable size, which would waste shadow map resolution.
// Drop triangles entirely outside the area (on the ground plane) holding the bulk of the vertices.
void DropBackdrops(RemasterMap *map) {
	float lo[3]{}, hi[3]{};
	for (int axis = 0; axis < 3; axis += 2) {
		std::vector<float> values;
		for (const RemasterMapBatch &batch : map->batches) {
			for (size_t i = axis; i < batch.vertices.size(); i += 5)
				values.push_back(batch.vertices[i]);
		}
		if (values.empty())
			return;
		std::sort(values.begin(), values.end());
		lo[axis] = values[values.size() / 10] - 300.0f;
		hi[axis] = values[values.size() - 1 - values.size() / 10] + 300.0f;
	}
	for (RemasterMapBatch &batch : map->batches) {
		std::vector<float> kept;
		for (size_t i = 0; i + 15 <= batch.vertices.size(); i += 15) {
			const float *t = &batch.vertices[i];
			bool far = true;
			for (int c = 0; c < 3; c++)
				far = far && (t[c * 5] < lo[0] || t[c * 5] > hi[0] || t[c * 5 + 2] < lo[2] || t[c * 5 + 2] > hi[2]);
			if (!far)
				kept.insert(kept.end(), t, t + 15);
		}
		batch.vertices.swap(kept);
	}
}

}  // namespace

bool RemasterMap::Matches(const void *vertices, int stride, int vertexCount) const {
	if (!vertices || vertexCount < 2 || stride < 12 || stride > 64)
		return false;
	return keys.count(PositionKey((const uint8_t *)vertices, (size_t)stride)) != 0;
}

bool RemasterMap::Inside(const void *vertex, int stride) const {
	float p[3];
	memcpy(p, (const uint8_t *)vertex + stride - 12, 12);
	for (int i = 0; i < 3; i++) {
		if (!(p[i] >= lo[i] - 10.0f && p[i] <= hi[i] + 10.0f))
			return false;
	}
	return true;
}

// Where is there something overhead? Worked out while loading, as it takes a while for a big level.
static void BuildRoofs(RemasterMap *map) {
	map->roofWidth = std::max(1, std::min(2048, (int)(map->hi[0] - map->lo[0]) + 1));
	map->roofDepth = std::max(1, std::min(2048, (int)(map->hi[2] - map->lo[2]) + 1));
	map->roofs.assign((size_t)map->roofWidth * map->roofDepth, -1e9f);
	for (const RemasterMapBatch &batch : map->batches) {
		// Leaves and fences let snow through.
		if (batch.alphaTest)
			continue;
		for (size_t i = 0; i + 15 <= batch.vertices.size(); i += 15) {
			const float *a = &batch.vertices[i], *b = a + 5, *c = a + 10;
			const float area = (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
			// Walls cover no ground.
			if (std::fabs(area) < 0.001f)
				continue;
			const int x0 = std::max(0, (int)(std::min({ a[0], b[0], c[0] }) - map->lo[0]));
			const int x1 = std::min(map->roofWidth - 1, (int)(std::max({ a[0], b[0], c[0] }) - map->lo[0]));
			const int z0 = std::max(0, (int)(std::min({ a[2], b[2], c[2] }) - map->lo[2]));
			const int z1 = std::min(map->roofDepth - 1, (int)(std::max({ a[2], b[2], c[2] }) - map->lo[2]));
			for (int z = z0; z <= z1; z++) {
				for (int x = x0; x <= x1; x++) {
					const float px = map->lo[0] + x + 0.5f - a[0], pz = map->lo[2] + z + 0.5f - a[2];
					const float u = (px * (c[2] - a[2]) - pz * (c[0] - a[0])) / area;
					const float v = (pz * (b[0] - a[0]) - px * (b[2] - a[2])) / area;
					if (u < 0.0f || v < 0.0f || u + v > 1.0f)
						continue;
					const float height = -(a[1] + u * (b[1] - a[1]) + v * (c[1] - a[1]));
					float &roof = map->roofs[(size_t)z * map->roofWidth + x];
					roof = std::max(roof, height);
				}
			}
		}
	}
}

bool ParseRemasterMap(const std::vector<uint8_t> &file, RemasterMap *map) {
	const Reader r{ file };
	if (!r.Tag(32, "RSFL"))
		return false;
	const size_t headerSize = r.U32(36);
	const uint32_t count = r.U32(48);
	if (count > 100000)
		return false;

	struct Entry {
		std::string name;
		size_t start;
	};
	std::vector<Entry> entries;
	size_t p = 52;
	for (uint32_t i = 0; i < count && p < file.size(); i++) {
		std::string name;
		const size_t end = r.Str(p, &name);
		const size_t q = (end + 1 + 3) & ~(size_t)3;
		entries.push_back({ name, headerSize + r.U32(q) });
		p = q + 12;
	}

	// The level is the .asr entry holding both the collision (PHEN) and the "Env" mesh.
	std::vector<Chunk> chunks;
	size_t env = 0;
	for (size_t i = 0; i < entries.size() && !env; i++) {
		const std::string lower = BaseName(entries[i].name);
		if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, ".asr") != 0)
			continue;
		const size_t a = entries[i].start;
		const size_t b = i + 1 < entries.size() ? entries[i + 1].start : file.size();
		if (a >= b || b > file.size())
			continue;
		chunks.clear();
		bool hasPhen = false;
		size_t candidate = 0;
		for (size_t q = a; q + 16 <= b;) {
			const size_t size = r.U32(q + 4);
			if (size < 16 || size > b - q) {
				// Some levels (Tatooine) have data without a chunk header in the middle. Look for the
				// next chunk that matters.
				do {
					q++;
				} while (q + 16 <= b && !((r.Tag(q, "PHEN") || r.Tag(q, "RSCF")) && r.U32(q + 4) >= 16 && r.U32(q + 4) <= b - q));
				continue;
			}
			const std::string tag((const char *)&file[q], 4);
			chunks.push_back({ tag, q, size });
			hasPhen = hasPhen || tag == "PHEN";
			if (tag == "RSCF" && r.Has(q + 28, 3) && !memcmp(&file[q + 28], "Env", 3))
				candidate = q;
			q += size;
		}
		if (hasPhen)
			env = candidate;
	}
	if (!env)
		return false;

	std::vector<std::string> textureNames;
	std::vector<std::string> materials;
	for (const Chunk &chunk : chunks) {
		if (chunk.tag == "TEXT" && textureNames.empty()) {
			for (size_t q = chunk.offset + 20; q < chunk.offset + chunk.size;) {
				if (!file[q]) {
					q++;
					continue;
				}
				std::string name;
				q = r.Str(q, &name) + 1;
				textureNames.push_back(BaseName(name));
			}
		}
	}
	for (const Chunk &chunk : chunks) {
		if (chunk.tag == "MTRL" && materials.empty()) {
			const uint32_t n = std::min(r.U32(chunk.offset + 16), 65536u);
			for (uint32_t i = 0; i < n; i++) {
				const uint32_t t = r.U32(chunk.offset + 20 + 36 * (size_t)i);
				materials.push_back(t < textureNames.size() ? textureNames[t] : std::string());
			}
		}
	}

	std::map<std::string, int> textureByName;
	for (size_t o = 0; o + 64 <= file.size(); o += 4) {
		if (!r.Tag(o, "RSCF"))
			continue;
		const size_t size = r.U32(o + 4);
		if (size < 64 || size > file.size() - o)
			continue;
		RemasterMapTexture tex;
		std::string name;
		if (DecodeTexture(r, o, size, &tex, &name)) {
			textureByName[name] = (int)map->textures.size();
			map->textures.push_back(std::move(tex));
		}
	}

	const uint64_t meshes = (uint64_t)r.U32(env + 36) + r.U32(env + 40);
	const uint32_t totalVertices = r.U32(env + 44);
	if (meshes > 100000 || totalVertices > 2000000)
		return false;
	size_t table = env + 52;
	size_t data = table + 20 * (size_t)meshes;
	std::map<std::pair<int, bool>, size_t> batchByKey;
	for (size_t i = 0; i < meshes; i++, table += 20) {
		const uint32_t w0 = r.U32(table);
		const uint32_t material = r.U32(table + 12);
		const size_t vertexCount = w0 & 0xFFFF;
		const size_t stride = (w0 >> 16) == 0x19e ? 20 : 24;
		if (!r.Has(data, vertexCount * stride))
			return false;
		const uint8_t *base = file.data() + data;
		data += vertexCount * stride;
		for (size_t k = 0; k + 1 < vertexCount; k++)
			map->keys.insert(PositionKey(base + k * stride, stride));

		const std::string texture = material < materials.size() ? materials[material] : std::string();
		// The ring of trees at the horizon and the water do not cast shadows.
		if (Contains(texture, { "treeskirt", "water" }))
			continue;
		// Only these have real holes. Elsewhere the alpha channel marks glowing or glossy texels of solid surfaces.
		const bool cutout = Contains(texture, { "bark", "burnt_tree", "leaves", "treebillboard", "bush", "plants",
			"window", "glass", "grate", "fence", "rails", "honeycomb", "grass", "total_tree", "adesivo", "girder", "bldg_bridge" });
		const auto found = textureByName.find(texture);
		const int textureIndex = found == textureByName.end() ? -1 : found->second;
		const bool alphaTest = textureIndex >= 0 && cutout;
		const auto key = std::make_pair(alphaTest ? textureIndex : -1, alphaTest);
		if (!batchByKey.count(key)) {
			batchByKey[key] = map->batches.size();
			map->batches.push_back({ key.first, alphaTest, {} });
		}
		std::vector<float> &out = map->batches[batchByKey[key]].vertices;

		auto position = [&](size_t k, float *xyz) {
			memcpy(xyz, base + k * stride + stride - 12, 12);
		};
		// Triangle strips, with repeated vertices joining the pieces.
		for (size_t k = 2; k < vertexCount; k++) {
			float t[3][3];
			for (int c = 0; c < 3; c++)
				position(k - 2 + c, t[c]);
			if (!memcmp(t[0], t[1], 12) || !memcmp(t[1], t[2], 12) || !memcmp(t[0], t[2], 12))
				continue;
			for (int c = 0; c < 3; c++) {
				int16_t uv[2];
				memcpy(uv, base + (k - 2 + c) * stride, 4);
				out.insert(out.end(), { t[c][0], t[c][1], t[c][2], uv[0] / 256.0f, uv[1] / 256.0f });
			}
		}
	}
	DropBackdrops(map);
	bool first = true;
	for (const RemasterMapBatch &batch : map->batches) {
		for (size_t i = 0; i + 5 <= batch.vertices.size(); i += 5) {
			for (int k = 0; k < 3; k++) {
				map->lo[k] = first ? batch.vertices[i + k] : std::min(map->lo[k], batch.vertices[i + k]);
				map->hi[k] = first ? batch.vertices[i + k] : std::max(map->hi[k], batch.vertices[i + k]);
			}
			first = false;
		}
	}
	if (map->keys.empty() || map->batches.empty())
		return false;
	BuildRoofs(map);
	return true;
}
