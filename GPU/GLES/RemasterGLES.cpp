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

#include <algorithm>
#include <map>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string>

#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/GPU/OpenGL/GLFeatures.h"
#include "Common/GPU/Shader.h"
#include "Common/Log.h"
#include "Common/StringUtils.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/sceCtrl.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/FileSystems/MetaFileSystem.h"
#include "Common/System/OSD.h"
#include "Core/System.h"
#include "Core/Util/PathUtil.h"
#include "GPU/Common/DrawEngineCommon.h"
#include "GPU/Common/FramebufferManagerCommon.h"
#include "GPU/GLES/RemasterGLES.h"
#include "GPU/GLES/ShaderManagerGLES.h"
#include "GPU/GPUState.h"
#include "GPU/ge_constants.h"

namespace {

// Fewer 3D flushes than this is not a game scene (menus, loading screens).
constexpr int MIN_SCENE_DRAWS = 30;
// Enough once a level is on screen. A corridor, or the death camera in one, draws less than twenty times.
constexpr int MIN_LEVEL_DRAWS = 6;
// Scenery draws found in a map file before that map is taken to be the one in play.
constexpr int MIN_MAP_MATCHES = 12;
// Texture unit for the shadow map, which the emulated GPU does not use.
constexpr int SHADOW_SLOT = 7;
constexpr int MODEL_SHADOW_SLOT = 6;
constexpr int NOISE_SLOT = 5;
// The model shadow map covers a square this wide (world units) in front of the camera.
constexpr float MODEL_SHADOW_AREA = 120.0f;
constexpr int MODEL_SHADOW_SIZE = 1280;
constexpr size_t MAX_CASTER_FLOATS = 90000 * 5;
// Shadows from what the game draws, in the game's units: a sharp box near the camera and a wider one beyond.
constexpr float LIVE_AREA = 120.0f;
constexpr float LIVE_FAR_AREA = 360.0f;
constexpr int LIVE_SHADOW_SIZE = 1536;
constexpr int LIVE_FAR_SIZE = 1024;
constexpr size_t MAX_LIVE_FLOATS = 240000 * 5;
// How many triangles may cast before the shadows' reach is drawn in, so that dense places cost about
// the same as open ones, and how far in it may go.
constexpr size_t LIVE_BUDGET = 22000;
// Driving: the wide map is kept, and drawn again after this much way, turn or time.
constexpr float FAR_KEEP_DISTANCE = 10.0f;
constexpr float FAR_KEEP_TURN = 0.966f;    // Cosine of 15 degrees.
constexpr double FAR_KEEP_SECONDS = 2.0;
// On foot the box of the model shadows stays where it is until it is this far from where it is wanted.
constexpr float MODEL_KEEP_DISTANCE = 10.0f;
// Grass beside the road, in world units.
constexpr int GRASS_TUFTS = 14000;
constexpr float GRASS_BOX = 56.0f;
constexpr float LIVE_MIN_REACH = 0.45f;
// Lowest sun used there. A lower one would put most of the ground in shadow.
constexpr float LIVE_MIN_ELEVATION = 20.0f;
constexpr float LIVE_SHADOW = 0.8f;
// Relief there fades out by this distance: it costs texture reads, and cannot be made out farther off.
constexpr float LIVE_RELIEF_REACH = 60.0f;
// Deeper than on Battlefront, whose textures have more contrast.
constexpr int LIVE_RELIEF = 60;
// Floating motes, in the game's units: they fill a cube around the camera and repeat beyond it.
constexpr int DUST_COUNT = 900;
constexpr float DUST_BOX = 28.0f;
constexpr float DUST_RADIUS = 0.04f;
// Rain, in a game whose overcast sky calls for it.
constexpr int RAIN_COUNT = 2600;
constexpr float RAIN_BOX = 36.0f;
constexpr float RAIN_SPEED = 16.0f;    // Units per second.
constexpr float RAIN_STREAK = 0.06f;   // Seconds of its fall that a streak shows.
constexpr int SPLASH_COUNT = 420;      // On the ground, at spots that stay put in the world.
constexpr int CAR_SPLASH_COUNT = 24;   // On the car, which travels with the camera.
constexpr float SPLASH_BOX = 26.0f;
constexpr float SPLASH_SECONDS = 0.32f;
// The camera falls back from the car as it speeds up, by this many world units at most.
constexpr float CAMERA_PULL = 1.6f;
constexpr float HANDHELD_FULL_SPEED = 40.0f;  // Units per second.
constexpr float HANDHELD_FULL_TURN = 0.7f;    // Radians per second.
constexpr float HANDHELD_MARGIN = 0.025f;
constexpr int SNOW_COUNT = 7000;
constexpr float SNOW_BOX = 36.0f;
constexpr float SNOW_RADIUS = 0.05f;
constexpr float VEHICLE_WIDTH = 2.5f;  // Wider than any part of a person.
constexpr float SHADOW_FADE_SECONDS = 0.25f;  // For model shadows to appear and go.
constexpr float VEHICLE_REACH = 40.0f;  // Pieces of one vehicle are no farther apart than this.
constexpr float MAX_HELD_SECONDS = 20.0f;
constexpr float SNOW_PACE = 1.2f;   // How hard the storm blows.
// The view banks toward the side the player moves to on foot: degrees at most, and the sideways
// speed (world units a second) where that starts and where it is complete.
constexpr float ROLL_DEGREES = 1.5f;
constexpr float ROLL_FROM_SPEED = 0.6f;
constexpr float ROLL_FULL_SPEED = 3.5f;
// One picture wipes away into the next, on loading, on respawn and on reaching space.
constexpr float WIPE_SECONDS = 0.7f;
constexpr float WIPE_SOFTNESS = 0.05f;  // Width of the edge, as a share of the way it travels.
// How long after the ground was last seen arriving in space still counts as having flown there.
constexpr double SPACE_SECONDS = 60.0;
constexpr double BOARD_AGAIN_SECONDS = 20.0;
// How dark the game makes what is behind its menus and the scoreboard.
constexpr int MENU_SHADE_ALPHA = 0x91;

struct CasterUB {
	float light[16];
	float alphaTest[4];
};

const UniformBufferDesc casterUBDesc{ sizeof(CasterUB), {
	{ "u_light", -1, -1, UniformType::MATRIX4X4, offsetof(CasterUB, light) },
	{ "u_alphaTest", -1, 0, UniformType::FLOAT4, offsetof(CasterUB, alphaTest) },
} };

const char *const casterVsSource = R"(
in vec3 a_position;
in vec2 a_texcoord0;
uniform mat4 u_light;
out vec2 v_uv;
void main() {
  v_uv = a_texcoord0;
  vec3 p = (u_light * vec4(a_position, 1.0)).xyz;
#ifdef DEPTH_ZERO_TO_ONE
  gl_Position = vec4(p.xy * 2.0 - 1.0, p.z, 1.0);
#else
  gl_Position = vec4(p * 2.0 - 1.0, 1.0);
#endif
}
)";

const char *const casterFsSource = R"(
uniform sampler2D s_tex;
uniform vec4 u_alphaTest;  // x: cut-out threshold, y: share of the pixels left out while fading.
in vec2 v_uv;
out vec4 fragColor;
void main() {
  if (u_alphaTest.x > 0.0 && texture(s_tex, v_uv).a < u_alphaTest.x) discard;
  // A fading shadow is a sparse one: the filtering turns that into a lighter shade.
  if (u_alphaTest.y > 0.0 && fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) < u_alphaTest.y) discard;
  fragColor = vec4(1.0);
}
)";

struct BlurUB {
	float zrow[4];   // m10, m14, m11, m15
	float vpz[4];    // viewport z center, z scale, render height, strength
	float region[4]; // used part of the texture (u, v), texel size (u, v)
	float range[4];  // distance where blur starts, distance over which it grows
};

const UniformBufferDesc blurUBDesc{ sizeof(BlurUB), {
	{ "u_zrow", -1, 0, UniformType::FLOAT4, offsetof(BlurUB, zrow) },
	{ "u_vpz", -1, 1, UniformType::FLOAT4, offsetof(BlurUB, vpz) },
	{ "u_region", -1, 2, UniformType::FLOAT4, offsetof(BlurUB, region) },
	{ "u_range", -1, 3, UniformType::FLOAT4, offsetof(BlurUB, range) },
} };

const char *const blurVsSource = R"(
in vec2 a_position;
in vec2 a_texcoord0;
uniform vec4 u_region;
out vec2 v_uv;
void main() {
  v_uv = a_texcoord0 * u_region.xy;
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

const char *const blurFsSource = R"(
uniform sampler2D s_depth;
uniform sampler2D s_color;
uniform vec4 u_zrow, u_vpz, u_region, u_range;
in vec2 v_uv;
out vec4 fragColor;

float blurAmount(vec2 uv) {
  float d = texture(s_depth, uv).r;
  if (d * 65536.0 < 2.0) return 1.0;  // Sky.
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float z = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  return clamp((-z - u_range.x) / u_range.y, 0.0, 1.0);
}
void main() {
  vec4 color = texture(s_color, v_uv);
  float f = blurAmount(v_uv);
  if (f <= 0.02) { fragColor = color; return; }
  vec3 sum = color.rgb;
  float total = 1.0;
  float radius = f * u_vpz.w * u_vpz.z / 170.0;
  for (int k = 0; k < 12; k++) {
    float a = float(k) * 2.399963;
    vec2 uv = clamp(v_uv + vec2(cos(a), sin(a)) * radius * sqrt((float(k) + 0.5) / 12.0) * u_region.zw,
                    vec2(0.0), u_region.xy - u_region.zw);
    // Sharp foreground must not bleed into the blurred background.
    float weight = min(1.0, blurAmount(uv) * 4.0);
    sum += texture(s_color, uv).rgb * weight;
    total += weight;
  }
  fragColor = vec4(sum / total, color.a);
}
)";

const char *const rollVsSource = R"(
in vec2 a_position;
in vec2 a_texcoord0;
out vec2 v_at;
void main() {
  v_at = a_texcoord0;
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

// The finished 3D picture turned about its middle, enlarged just enough to keep the corners covered.
const char *const rollFsSource = R"(
uniform sampler2D s_color;
uniform vec4 u_region, u_turn, u_size;
in vec2 v_at;
out vec4 fragColor;
void main() {
  vec2 p = (v_at - 0.5) * u_size.xy;
  vec2 q = vec2(u_turn.x * p.x - u_turn.y * p.y, u_turn.y * p.x + u_turn.x * p.y) * u_turn.z;
  fragColor = texture(s_color, ((q + u_size.zw) / u_size.xy + 0.5) * u_region.xy);
}
)";

struct RollUB {
	float region[4];  // used part of the texture
	float turn[4];    // cosine, sine, one over the enlargement
	float size[4];    // the screen in PSP pixels
};

const UniformBufferDesc rollUBDesc{ sizeof(RollUB), {
	{ "u_region", -1, 0, UniformType::FLOAT4, offsetof(RollUB, region) },
	{ "u_turn", -1, 1, UniformType::FLOAT4, offsetof(RollUB, turn) },
	{ "u_size", -1, 2, UniformType::FLOAT4, offsetof(RollUB, size) },
} };

// The old picture, wiped away to show the new one. Uses the vertex shader of the roll.
const char *const wipeFsSource = R"(
uniform sampler2D s_old;
uniform sampler2D s_new;
uniform vec4 u_region, u_how, u_edge;  // u_how: progress, style, direction.
in vec2 v_at;
out vec4 fragColor;
void main() {
  vec2 uv = v_at * u_region.xy;
  vec2 p = v_at - 0.5;
  float where;
  if (u_how.y < 0.5) {
    // A straight edge: sideways, up or down, or across a diagonal.
    where = dot(p, u_how.zw) / (abs(u_how.z) + abs(u_how.w)) + 0.5;
  } else if (u_how.y < 1.5) {
    // A clock hand, from twelve o'clock, either way round.
    where = fract(atan(p.x * 480.0 * u_how.z, -p.y * 272.0) / 6.2831853);
  } else {
    // A circle that opens from the middle or closes on it.
    where = length(p * vec2(480.0, 272.0)) / length(vec2(240.0, 136.0));
    if (u_how.z < 0.0) where = 1.0 - where;
  }
  float soft = u_edge.x;
  float edge = u_how.x * (1.0 + 2.0 * soft) - soft;
  float shown = 1.0 - smoothstep(edge - soft, edge + soft, where);
  fragColor = mix(texture(s_old, uv), texture(s_new, uv), shown);
}
)";

struct WipeUB {
	float region[4];
	float how[4];
	float edge[4];
};

const UniformBufferDesc wipeUBDesc{ sizeof(WipeUB), {
	{ "u_region", -1, 0, UniformType::FLOAT4, offsetof(WipeUB, region) },
	{ "u_how", -1, 1, UniformType::FLOAT4, offsetof(WipeUB, how) },
	{ "u_edge", -1, 2, UniformType::FLOAT4, offsetof(WipeUB, edge) },
} };

const char *const groundVsSource = R"(
in vec2 a_position;
in vec2 a_texcoord0;
uniform vec4 u_region;
out vec2 v_uv;
void main() {
  v_uv = a_texcoord0 * u_region.xy;
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

// Rebuilds each pixel's position in camera space from depth, and looks it up in the shadow map.
const char *const groundFsSource = R"(
uniform sampler2D s_depth;
uniform highp sampler2DShadow s_shadow;
uniform highp sampler2DShadow s_far;
uniform mat4 u_light, u_lightFar;
uniform vec4 u_zrow, u_vpz, u_proj, u_screen, u_region, u_params, u_up, u_far;
in vec2 v_uv;
out vec4 fragColor;

void main() {
  float d = texture(s_depth, v_uv).r;
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float z = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  float w = u_zrow.z * z + u_zrow.w;
  vec2 ndc = v_uv * u_screen.xz + u_screen.yw;
  vec3 pos = vec3((ndc * w - u_proj.zw * z) / u_proj.xy, z);
  vec3 face = normalize(cross(dFdx(pos), dFdy(pos)));
  if (dot(face, pos) > 0.0) face = -face;
  // Away from the surface a little, so that it does not shade itself.
  vec3 c = (u_light * vec4(pos + face * u_params.w, 1.0)).xyz;
  // The sharp map where it reaches, and the wide one everywhere else.
  bool near = min(c.x, c.y) > 0.01 && max(c.x, c.y) < 0.99;
  float texel = u_params.x, bias = u_vpz.w;
  if (!near) {
    c = (u_lightFar * vec4(pos + face * u_far.z, 1.0)).xyz;
    texel = u_far.x;
    bias = u_far.y;
  }
  float fade = 1.0 - smoothstep(u_params.y, u_params.z, -z);
  if (d * 65536.0 < 2.0 || fade <= 0.0 || c.x <= 0.0 || c.y <= 0.0 || c.x >= 1.0 || c.y >= 1.0 || c.z >= 1.0) {
    fragColor = vec4(1.0);
    return;
  }
  // Less detail with distance: nine samples up close, then four, then one.
  int side = -z < 40.0 ? 3 : (-z < 100.0 ? 2 : 1);
  float spread = side == 2 ? 1.5 : 1.0;
  float open = 0.0;
  for (int x = 0; x < side; x++) {
    for (int y = 0; y < side; y++) {
      vec3 at = vec3(c.xy + (vec2(x, y) - float(side - 1) * 0.5) * spread * texel, c.z - bias);
      open += near ? texture(s_shadow, at) : texture(s_far, at);
    }
  }
  // Full strength on the ground. Upright things, leaves above all, would turn black in their own shade.
  float flatness = smoothstep(0.4, 0.8, abs(dot(face, u_up.xyz)));
  float shade = (1.0 - open / float(side * side)) * u_vpz.z * fade * mix(0.35, 1.0, flatness);
  fragColor = vec4(mix(vec3(1.0), vec3(0.45, 0.48, 0.6), shade), 1.0);
}
)";

const char *const dustVsSource = R"(
in vec3 a_position;
in vec2 a_texcoord0;
uniform vec4 u_region;
out vec2 v_corner;
out vec2 v_uv;
out float v_z;
void main() {
  v_corner = a_texcoord0;
  v_uv = (a_position.xy * 0.5 + 0.5) * u_region.xy;
  v_z = a_position.z;
  gl_Position = vec4(a_position.xy, 0.0, 1.0);
}
)";

// A soft round mote that fades into whatever it goes behind.
const char *const dustFsSource = R"(
uniform sampler2D s_depth;
uniform sampler2D s_color;
uniform vec4 u_zrow, u_vpz, u_color, u_range;
in vec2 v_corner;
in vec2 v_uv;
in float v_z;
out vec4 fragColor;

void main() {
  // The corners of the square show nothing: leave before reading any texture.
  float round = 1.0 - smoothstep(0.2, 1.0, length(v_corner));
  // Rain (color.a of 2) is a streak instead: soft at the sides, fading out along its tail.
  if (u_color.a > 1.5) round = (1.0 - smoothstep(0.15, 1.0, abs(v_corner.x))) * clamp((0.75 - v_corner.y) / 1.1, 0.0, 1.0);
  if (round <= 0.0) discard;
  float d = texture(s_depth, v_uv).r;
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float sceneZ = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  float open = d * 65536.0 < 2.0 ? 1.0 : clamp((v_z - sceneZ) * 2.0, 0.0, 1.0);
  // Neither in the player's face nor popping in at the edge of the cube.
  float range = smoothstep(1.0, 3.0, -v_z) * (1.0 - smoothstep(u_range.x, u_range.y, -v_z));
  // How visible they are depends on what is behind: z over light, w over dark.
  float alpha = u_range.z;
  if (u_range.w != u_range.z)
    alpha = mix(u_range.w, u_range.z, smoothstep(0.2, 0.65, dot(texture(s_color, v_uv).rgb, vec3(0.3, 0.6, 0.1))));
  fragColor = vec4(u_color.rgb, alpha * open * round * range);
}
)";

struct DustUB {
	float zrow[4];
	float vpz[4];
	float color[4];
	float region[4];
	float range[4];  // fade out start and end, opacity over light and over dark
};

const UniformBufferDesc dustUBDesc{ sizeof(DustUB), {
	{ "u_zrow", -1, 0, UniformType::FLOAT4, offsetof(DustUB, zrow) },
	{ "u_vpz", -1, 1, UniformType::FLOAT4, offsetof(DustUB, vpz) },
	{ "u_color", -1, 2, UniformType::FLOAT4, offsetof(DustUB, color) },
	{ "u_region", -1, 3, UniformType::FLOAT4, offsetof(DustUB, region) },
	{ "u_range", -1, 4, UniformType::FLOAT4, offsetof(DustUB, range) },
} };

struct GroundUB {
	float light[16];
	float zrow[4];    // m10, m14, m11, m15
	float vpz[4];     // viewport z center, z scale, strength, depth bias
	float proj[4];    // m0, m5, m8, m9
	float screen[4];  // texture coordinate to NDC: x scale and offset, y scale and offset
	float region[4];  // used part of the texture
	float params[4];  // shadow texel, fade start, fade end, normal offset
	float up[4];      // world up in camera space
	float lightFar[16];
	float far[4];     // wide map: texel, depth bias, normal offset
};

const UniformBufferDesc groundUBDesc{ sizeof(GroundUB), {
	{ "u_light", -1, -1, UniformType::MATRIX4X4, offsetof(GroundUB, light) },
	{ "u_zrow", -1, 0, UniformType::FLOAT4, offsetof(GroundUB, zrow) },
	{ "u_vpz", -1, 1, UniformType::FLOAT4, offsetof(GroundUB, vpz) },
	{ "u_proj", -1, 2, UniformType::FLOAT4, offsetof(GroundUB, proj) },
	{ "u_screen", -1, 3, UniformType::FLOAT4, offsetof(GroundUB, screen) },
	{ "u_region", -1, 4, UniformType::FLOAT4, offsetof(GroundUB, region) },
	{ "u_params", -1, 5, UniformType::FLOAT4, offsetof(GroundUB, params) },
	{ "u_up", -1, 6, UniformType::FLOAT4, offsetof(GroundUB, up) },
	{ "u_lightFar", -1, -1, UniformType::MATRIX4X4, offsetof(GroundUB, lightFar) },
	{ "u_far", -1, 7, UniformType::FLOAT4, offsetof(GroundUB, far) },
} };

// Rain: a darker day, a wet road and puddles that mirror the picture, blurred and stirred by the drops.
// Uses the vertex shader of the roll.
const char *const weatherFsSource = R"(
uniform highp sampler2D s_depth;
uniform sampler2D s_color;
uniform vec4 u_zrow, u_vpz, u_proj, u_screen, u_region, u_up, u_east, u_north, u_at, u_low, u_high, u_sky;
in vec2 v_at;
out vec4 fragColor;

vec3 positionAt(vec2 at, float d) {
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float z = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  float w = u_zrow.z * z + u_zrow.w;
  vec2 ndc = at * u_screen.xz + u_screen.yw;
  return vec3((ndc * w - u_proj.zw * z) / u_proj.xy, z);
}

float hash(vec2 p) {
  p = fract(p * vec2(0.1031, 0.1030));
  p += dot(p, p.yx + 33.33);
  return fract((p.x + p.y) * p.x);
}

float noise(vec2 p) {
  vec2 i = floor(p), f = fract(p);
  f = f * f * (3.0 - 2.0 * f);
  return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x), mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0)), f.x), f.y);
}

vec3 colorAt(vec2 at) {
  return texture(s_color, clamp(at, 0.002, 0.998) * u_region.xy).rgb;
}

void main() {
  float wet = u_vpz.z, time = u_vpz.w;
  vec3 color = colorAt(v_at);
  float d = texture(s_depth, v_at * u_region.xy).r;
  vec3 pos = positionAt(v_at, d);
  // The whole day is dimmer and greyer.
  float grey = dot(color, vec3(0.3, 0.6, 0.1));
  vec3 dim = mix(color, vec3(grey), 0.2 * wet) * mix(vec3(1.0), vec3(0.72, 0.75, 0.8), wet);
  fragColor = vec4(dim, 1.0);
  vec3 face = normalize(cross(dFdx(pos), dFdy(pos)));
  if (dot(face, pos) > 0.0) face = -face;
  float height = dot(pos, u_up.xyz);
  float flatness = smoothstep(0.9, 0.97, dot(face, u_up.xyz)) * (1.0 - smoothstep(35.0, 60.0, -pos.z));
  // Only what is under the camera is ground, and not the car in front of it.
  flatness *= smoothstep(0.3, 0.9, -height);
  if (all(greaterThan(pos, u_low.xyz)) && all(lessThan(pos, u_high.xyz))) flatness = 0.0;
  if (d * 65536.0 < 2.0 || flatness <= 0.0) return;

  vec2 world = vec2(dot(pos, u_east.xyz), dot(pos, u_north.xyz)) + u_at.xy;
  float patches = noise(world * 0.35) * 0.7 + noise(world * 1.3) * 0.3;
  float puddle = smoothstep(0.52, 0.6, patches) * flatness;
  // Water stands on the road, hardly on grass.
  puddle *= 1.0 - 0.85 * clamp((color.g - max(color.r, color.b)) * 14.0, 0.0, 1.0);
  // Wet all over, darker than dry.
  dim *= 1.0 - 0.22 * flatness * wet;

  // Rings where drops hit the water.
  vec2 cell = floor(world * 2.2), inside = fract(world * 2.2) - 0.5;
  float age = fract(time * 1.7 + hash(cell));
  float ring = (1.0 - smoothstep(0.02, 0.09, abs(length(inside) - age * 0.45))) * (1.0 - age) * step(0.65, hash(cell + 7.0));

  vec3 ray = reflect(normalize(pos), u_up.xyz);
  vec3 mirrored = u_sky.rgb * 1.1;
  if (puddle > 0.01) {
    float reach = 0.4, step = 0.4;
    for (int i = 0; i < 14; i++) {
      vec3 p = pos + ray * reach;
      float w = u_zrow.z * p.z + u_zrow.w;
      vec2 at = ((u_proj.xy * p.xy + u_proj.zw * p.z) / w - u_screen.yw) / u_screen.xz;
      if (w <= 0.0 || at.x <= 0.0 || at.x >= 1.0 || at.y <= 0.0 || at.y >= 1.0) break;
      float there = texture(s_depth, at * u_region.xy).r;
      float behind = positionAt(at, there).z - p.z;
      if (behind > 0.0 && behind < step * 2.0 + 0.5) {
        at.x += ring * 0.004;
        vec2 px = vec2(1.0 / 480.0, 1.0 / 272.0);
        mirrored = (colorAt(at) * 2.0 + colorAt(at + vec2(1.0, 2.5) * px) + colorAt(at - vec2(1.0, 2.5) * px)
          + colorAt(at + vec2(-1.0, 5.0) * px) + colorAt(at - vec2(-1.0, 5.0) * px)) / 6.0 * 0.9;
        break;
      }
      step *= 1.3;
      reach += step;
    }
  }
  // Water mirrors more the flatter one looks at it.
  float glance = pow(1.0 - clamp(dot(-normalize(pos), u_up.xyz), 0.0, 1.0), 3.0);
  vec3 result = mix(dim, u_sky.rgb, (0.04 + 0.2 * glance) * flatness * wet);
  result = mix(result, mirrored, (0.55 + 0.4 * glance) * puddle * wet);
  result += ring * 0.1 * puddle * wet;
  fragColor = vec4(result, 1.0);
}
)";

struct WeatherUB {
	float zrow[4];
	float vpz[4];     // viewport z center, z scale, wetness, time
	float proj[4];
	float screen[4];  // share of the screen to NDC
	float region[4];
	float up[4];      // world up and the two ground axes, in camera space
	float east[4];
	float north[4];
	float at[4];      // the camera over the ground
	float low[4];     // the box of the car, in camera space
	float high[4];
	float sky[4];
};

const UniformBufferDesc weatherUBDesc{ sizeof(WeatherUB), {
	{ "u_zrow", -1, 0, UniformType::FLOAT4, offsetof(WeatherUB, zrow) },
	{ "u_vpz", -1, 1, UniformType::FLOAT4, offsetof(WeatherUB, vpz) },
	{ "u_proj", -1, 2, UniformType::FLOAT4, offsetof(WeatherUB, proj) },
	{ "u_screen", -1, 3, UniformType::FLOAT4, offsetof(WeatherUB, screen) },
	{ "u_region", -1, 4, UniformType::FLOAT4, offsetof(WeatherUB, region) },
	{ "u_up", -1, 5, UniformType::FLOAT4, offsetof(WeatherUB, up) },
	{ "u_east", -1, 6, UniformType::FLOAT4, offsetof(WeatherUB, east) },
	{ "u_north", -1, 7, UniformType::FLOAT4, offsetof(WeatherUB, north) },
	{ "u_at", -1, 8, UniformType::FLOAT4, offsetof(WeatherUB, at) },
	{ "u_low", -1, 9, UniformType::FLOAT4, offsetof(WeatherUB, low) },
	{ "u_high", -1, 10, UniformType::FLOAT4, offsetof(WeatherUB, high) },
	{ "u_sky", -1, 11, UniformType::FLOAT4, offsetof(WeatherUB, sky) },
} };

// A splash wherever a drop meets what is on screen: placed by looking up the depth there, so it works
// on any surface of any game.
const char *const splashVsSource = R"(
uniform highp sampler2D s_depth;
uniform vec4 u_zrow, u_vpz, u_region;
in vec3 a_position;  // where on screen, and how far it is meant to be
in vec2 a_texcoord0; // the corner, with the shape and the age packed in
out vec2 v_corner;
out float v_age;
out float v_shape;
out float v_alpha;
void main() {
  float d = texture(s_depth, a_position.xy * u_region.xy).r;
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float z = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  float far = max(a_position.z, 1.0);
  vec2 code = floor((a_texcoord0 + 2.0) / 4.0);
  v_corner = a_texcoord0 - code * 4.0;
  v_shape = code.x;
  v_age = code.y / 64.0;
  // Only where there is something about that far away: not through walls, not out over a drop.
  float fits = 1.0 - smoothstep(0.7, 1.0, abs(-z - far) / (1.0 + 0.15 * far));
  v_alpha = d * 65536.0 >= 2.0 ? fits * (1.0 - smoothstep(14.0, 24.0, far)) : 0.0;
  // Each pixel of the drawing is about one of the PSP's, more up close and less far off.
  float scale = clamp(8.0 / far, 0.55, 1.4);
  vec2 size = vec2(4.5 / 480.0, 3.0 / 272.0) * scale;
  // Standing on its spot: the drawing is above it.
  vec2 at = a_position.xy + (v_corner - vec2(0.0, 1.0)) * size * vec2(1.0, -1.0);
  gl_Position = vec4(at * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Soft like the game's own particle textures: a faint flat ring and a little crown of droplets that rises,
// opens and falls back. -y of the corner is up.
const char *const splashFsSource = R"(
uniform vec4 u_color;
in vec2 v_corner;
in float v_age;
in float v_shape;
in float v_alpha;
out vec4 fragColor;
void main() {
  // The spot is at the bottom of the square.
  vec2 p = vec2(v_corner.x, v_corner.y - 0.7);
  float ring = 1.0 - smoothstep(0.0, 0.35, abs(length(vec2(p.x, p.y * 3.2)) - 0.2 - 0.6 * v_age));
  float thrown = 0.0;
  for (int i = 0; i < 5; i++) {
    float k = fract(sin(v_shape * 12.9898 + float(i) * 78.233) * 43758.5453);
    float side = (float(i) - 2.0) * 0.2 + (k - 0.5) * 0.25;
    float up = (1.0 + 1.6 * k) * v_age * (1.0 - v_age);
    vec2 away = p - vec2(side * (0.35 + 1.2 * v_age), -up * 1.8);
    // Each is a short stroke along its way.
    vec2 along = normalize(vec2(side, -(1.0 + 1.6 * k) * (1.0 - 2.0 * v_age) * 1.8));
    float t = dot(away, along);
    float off = length(vec2(away.x * along.y - away.y * along.x, t * 0.45));
    thrown = max(thrown, 1.0 - smoothstep(0.02, 0.17, off));
  }
  float alpha = max(ring * 0.4, thrown * 0.85) * (1.0 - v_age * v_age) * v_alpha * u_color.a;
  if (alpha <= 0.004) discard;
  fragColor = vec4(u_color.rgb, alpha);
}
)";

// Grass: tufts of thin blades at spots that stay put in the world. Each finds the ground under it in the
// depth of the finished scene, and takes its color from it. Only green ground near the height of the road.
const char *const grassVsSource = R"(
uniform highp sampler2D s_depth;
uniform sampler2D s_color;
uniform vec4 u_zrow, u_vpz, u_proj, u_screen, u_region, u_up, u_east, u_north, u_at;
in vec3 a_position;  // where in the square, and a number of its own
in vec2 a_texcoord0; // -1, 0 or 1 across the blade with which blade it is packed in, and 1 at the tip
out vec3 v_color;
out float v_far;

vec3 positionAt(vec2 at, float d) {
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float z = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  float w = u_zrow.z * z + u_zrow.w;
  vec2 ndc = at * u_screen.xz + u_screen.yw;
  return vec3((ndc * w - u_proj.zw * z) / u_proj.xy, z);
}

vec2 screenAt(vec3 p) {
  float w = u_zrow.z * p.z + u_zrow.w;
  return ((u_proj.xy * p.xy + u_proj.zw * p.z) / w - u_screen.yw) / u_screen.xz;
}

void main() {
  float blade = floor((a_texcoord0.x + 2.0) / 4.0);
  float side = a_texcoord0.x - blade * 4.0;
  vec2 spot = mod(a_position.xy * GRASS_BOX - u_at.xy - u_at.zw + 0.5 * GRASS_BOX, GRASS_BOX) - 0.5 * GRASS_BOX + u_at.zw;
  float height = u_up.w;
  vec3 root = vec3(0.0), ground = vec3(0.0);
  vec2 at = vec2(0.0);
  bool there = true;
  // Up or down to the ground that is really there, which takes two looks.
  for (int i = 0; i < 3; i++) {
    root = u_east.xyz * spot.x + u_north.xyz * spot.y + u_up.xyz * height;
    at = screenAt(root);
    there = root.z < -1.0 && at.x > 0.0 && at.x < 1.0 && at.y > 0.0 && at.y < 1.0;
    if (!there) break;
    float d = texture(s_depth, at * u_region.xy).r;
    there = d * 65536.0 >= 2.0;
    ground = positionAt(at, d);
    height = clamp(dot(ground, u_up.xyz), u_up.w - 1.2, u_up.w + 1.2);
  }
  float far = -root.z;
  there = there && length(ground - root) < 0.35 + 0.02 * far;
  vec3 c = there ? texture(s_color, at * u_region.xy).rgb : vec3(0.0);
  float green = c.g - max(c.r * 0.98, c.b);
  there = there && green > 0.022 && c.g > c.b * 1.1 && c.g < 0.72;
  float fade = 1.0 - smoothstep(32.0, 46.0, far);
  float own = fract(a_position.z * 7.31 + blade * 0.37);
  float tall = (0.24 + 0.24 * own) * fade;
  // The blades of a tuft stand a little apart and lean their own ways.
  float turn = own * 6.2832 + blade * 2.1;
  vec3 aside = u_east.xyz * cos(turn) + u_north.xyz * sin(turn);
  vec3 p = root + aside * 0.09 * blade;
  if (a_texcoord0.y > 0.5) p += u_up.xyz * tall + aside * tall * 0.4;
  // Wider far off, or they would be thinner than a pixel.
  else p += vec3(side * max(0.035, far * 0.0022), 0.0, 0.0);
  float tone = 0.82 + 0.4 * fract(a_position.z * 31.0 + blade * 0.61);
  v_color = c * tone * mix(0.7, 1.35, a_texcoord0.y) * vec3(1.0, 1.04, 0.9);
  v_far = far;
  gl_Position = there && fade > 0.0 ? vec4(screenAt(p) * 2.0 - 1.0, 0.0, 1.0) : vec4(2.0, 2.0, 2.0, 1.0);
}
)";

const char *const grassFsSource = R"(
uniform highp sampler2D s_depth;
uniform vec4 u_zrow, u_vpz;
in vec3 v_color;
in float v_far;
out vec4 fragColor;
void main() {
  float d = texture(s_depth, gl_FragCoord.xy / vec2(textureSize(s_depth, 0))).r;
  float n = (d * 65536.0 - u_vpz.x) / u_vpz.y;
  float z = (u_zrow.y - n * u_zrow.w) / (n * u_zrow.z - u_zrow.x);
  // Behind the car, a trunk or a wall.
  if (d * 65536.0 >= 2.0 && -z < v_far - 0.7) discard;
  fragColor = vec4(v_color, 1.0);
}
)";

struct GrassUB {
	float zrow[4];
	float vpz[4];
	float proj[4];
	float screen[4];
	float region[4];
	float up[4];    // world up in camera space, and the height of the road along it
	float east[4];
	float north[4];
	float at[4];    // the camera over the ground, and the middle of the square ahead of it
};

const UniformBufferDesc grassUBDesc{ sizeof(GrassUB), {
	{ "u_zrow", -1, 0, UniformType::FLOAT4, offsetof(GrassUB, zrow) },
	{ "u_vpz", -1, 1, UniformType::FLOAT4, offsetof(GrassUB, vpz) },
	{ "u_proj", -1, 2, UniformType::FLOAT4, offsetof(GrassUB, proj) },
	{ "u_screen", -1, 3, UniformType::FLOAT4, offsetof(GrassUB, screen) },
	{ "u_region", -1, 4, UniformType::FLOAT4, offsetof(GrassUB, region) },
	{ "u_up", -1, 5, UniformType::FLOAT4, offsetof(GrassUB, up) },
	{ "u_east", -1, 6, UniformType::FLOAT4, offsetof(GrassUB, east) },
	{ "u_north", -1, 7, UniformType::FLOAT4, offsetof(GrassUB, north) },
	{ "u_at", -1, 8, UniformType::FLOAT4, offsetof(GrassUB, at) },
} };

struct SplashUB {
	float zrow[4];
	float vpz[4];
	float region[4];
	float color[4];
};

const UniformBufferDesc splashUBDesc{ sizeof(SplashUB), {
	{ "u_zrow", -1, 0, UniformType::FLOAT4, offsetof(SplashUB, zrow) },
	{ "u_vpz", -1, 1, UniformType::FLOAT4, offsetof(SplashUB, vpz) },
	{ "u_region", -1, 2, UniformType::FLOAT4, offsetof(SplashUB, region) },
	{ "u_color", -1, 3, UniformType::FLOAT4, offsetof(SplashUB, color) },
} };

bool IsIdentityView(const float *m) {
	static const float identity[12] = { 1,0,0, 0,1,0, 0,0,1, 0,0,0 };
	for (int i = 0; i < 12; i++) {
		if (std::fabs(m[i] - identity[i]) > 0.001f)
			return false;
	}
	return true;
}

float Dot(const float *a, const float *b) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

void Normalize(float *v) {
	const float len = sqrtf(Dot(v, v));
	for (int i = 0; i < 3; i++)
		v[i] /= len > 0.0f ? len : 1.0f;
}

// The look, tuned on Elite Squadron. Percentages unless noted.
constexpr int SUN_SHADOW = 65;
constexpr int SUN_LIGHT = 55;
constexpr int SUN_WARMTH = 80;
constexpr int SUN_AZIMUTH = 359;    // Degrees.
constexpr int SUN_ELEVATION = 40;   // Degrees above the horizon.
constexpr int SHADOW_TINT = 0;      // Blue.
constexpr int SHADOW_SOFTNESS = 30;
constexpr int SHADOW_DISTANCE = 330;  // World units.
constexpr int SHADOW_BIAS = 85;
constexpr int SHADOW_MAP_SIZE = 4096;
constexpr int MODEL_SHADOW = 100;
constexpr int RELIEF = 20;          // Scenery.
constexpr int LIGHTS = 130;
constexpr int LIGHT_RADIUS = 8;     // World units.
constexpr int DOF = 80;
constexpr int DOF_DISTANCE = 65;    // World units.
// Inside a ship there is no sun. Characters and vehicles still drop a shadow, from nearly overhead.
constexpr int INTERIOR_ELEVATION = 75;

bool SunEnabled() {
	return g_Config.bRemaster;
}

// The level files of the planet the game last opened, as names below ENVS ("YAVN/YAVNGR.PSP").
struct DiscLevels {
	std::string gameID;
	std::vector<std::string> files;
	std::map<u32, std::string> sectors;  // For games that open by sector number.
	int version = 0;
};
DiscLevels g_discLevels;

const char *const DISC_ENVS = "disc0:/PSP_GAME/USRDIR/ENVS";

}  // namespace

void RemasterNoteOpen(const char *path) {
	if (!path)
		return;
	std::string lower = path;
	for (char &c : lower)
		c = c == '\\' ? '/' : (c >= 'A' && c <= 'Z' ? c + 32 : c);
	const size_t lbn = lower.find("sce_lbn");
	const size_t envs = lower.find("envs/");
	if (lbn == std::string::npos && envs == std::string::npos)
		return;
	DiscLevels &levels = g_discLevels;
	const std::string gameID = g_paramSFO.GetDiscID();
	if (levels.gameID != gameID) {
		const int version = levels.version + 1;
		levels = DiscLevels();
		levels.gameID = gameID;
		levels.version = version;
	}
	std::string file;
	if (envs != std::string::npos) {
		file = std::string(path).substr(envs + 5);
		std::replace(file.begin(), file.end(), '\\', '/');
	} else {
		if (levels.sectors.empty()) {
			for (const PSPFileInfo &planet : pspFileSystem.GetDirListing(DISC_ENVS)) {
				if (planet.type != FILETYPE_DIRECTORY || planet.name == "." || planet.name == "..")
					continue;
				for (const PSPFileInfo &entry : pspFileSystem.GetDirListing(std::string(DISC_ENVS) + "/" + planet.name))
					levels.sectors[entry.startSector] = planet.name + "/" + entry.name;
			}
		}
		const auto found = levels.sectors.find((u32)strtoul(lower.c_str() + lbn + 7, nullptr, 16));
		if (found == levels.sectors.end())
			return;
		file = found->second;
	}
	// Ground, inside a ship, and space.
	if (!endsWithNoCase(file, "gr.psp") && !endsWithNoCase(file, "in.psp") && !endsWithNoCase(file, "sp.psp"))
		return;
	for (const std::string &known : levels.files) {
		if (equalsNoCase(known, file))
			return;
	}
	// Another planet: the previous one is no longer needed. Files of one planet share their first letters.
	const std::string name = file.substr(file.find_last_of('/') + 1);
	levels.files.erase(std::remove_if(levels.files.begin(), levels.files.end(), [&](const std::string &known) {
		return !startsWithNoCase(known.substr(known.find_last_of('/') + 1), name.substr(0, 4));
	}), levels.files.end());
	levels.files.push_back(file);
	levels.version++;
}

bool RemasterGLES::CreateObjects(Draw::DrawContext *draw) {
	using namespace Draw;
	const std::string header = gl_extensions.IsGLES ?
		"#version 300 es\nprecision highp float;\nprecision highp sampler2D;\n" : "#version 330\n";
	auto compile = [&](ShaderStage stage, const char *source, const char *tag) {
		const std::string code = header + source;
		return draw->CreateShaderModule(stage, GLSL_3xx, (const uint8_t *)code.c_str(), code.size(), tag);
	};
	// PPSSPP switches clip space depth to 0..1 where the driver allows it. The shadow map must store 0..1 either way.
	const bool zeroToOne = gl_extensions.ARB_clip_control || gl_extensions.EXT_clip_control;
	const std::string casterVsCode = std::string(zeroToOne ? "#define DEPTH_ZERO_TO_ONE\n" : "") + casterVsSource;
	ShaderModule *casterVs = compile(ShaderStage::Vertex, casterVsCode.c_str(), "remaster_caster_vs");
	ShaderModule *casterFs = compile(ShaderStage::Fragment, casterFsSource, "remaster_caster_fs");
	ShaderModule *blurVs = compile(ShaderStage::Vertex, blurVsSource, "remaster_blur_vs");
	ShaderModule *blurFs = compile(ShaderStage::Fragment, blurFsSource, "remaster_blur_fs");
	ShaderModule *groundVs = compile(ShaderStage::Vertex, groundVsSource, "remaster_ground_vs");
	ShaderModule *groundFs = compile(ShaderStage::Fragment, groundFsSource, "remaster_ground_fs");
	if (!casterVs || !casterFs || !blurVs || !blurFs || !groundVs || !groundFs) {
		ERROR_LOG(Log::G3D, "Remaster: shader compilation failed");
		return false;
	}

	static const InputLayoutDesc casterLayoutDesc = { 20, {
		{ SEM_POSITION, DataFormat::R32G32B32_FLOAT, 0 },
		{ SEM_TEXCOORD0, DataFormat::R32G32_FLOAT, 12 },
	} };
	static const InputLayoutDesc blurLayoutDesc = { 16, {
		{ SEM_POSITION, DataFormat::R32G32_FLOAT, 0 },
		{ SEM_TEXCOORD0, DataFormat::R32G32_FLOAT, 8 },
	} };
	InputLayout *casterLayout = draw->CreateInputLayout(casterLayoutDesc);
	InputLayout *blurLayout = draw->CreateInputLayout(blurLayoutDesc);
	BlendState *blend = draw->CreateBlendState({ false, 0xF });
	DepthStencilStateDesc depthDesc{};
	depthDesc.depthTestEnabled = true;
	depthDesc.depthWriteEnabled = true;
	depthDesc.depthCompare = Comparison::LESS_EQUAL;
	DepthStencilState *depthWrite = draw->CreateDepthStencilState(depthDesc);
	DepthStencilState *noDepth = draw->CreateDepthStencilState(DepthStencilStateDesc{});
	RasterState *raster = draw->CreateRasterState({});

	static const SamplerDef casterSamplers[] = { { 0, "s_tex" } };
	static const SamplerDef blurSamplers[] = { { 0, "s_depth" }, { 1, "s_color" } };
	PipelineDesc casterDesc{ Primitive::TRIANGLE_LIST, { casterVs, casterFs }, casterLayout, depthWrite, blend, raster, &casterUBDesc, casterSamplers };
	PipelineDesc blurDesc{ Primitive::TRIANGLE_LIST, { blurVs, blurFs }, blurLayout, noDepth, blend, raster, &blurUBDesc, blurSamplers };
	caster_ = draw->CreateGraphicsPipeline(casterDesc, "remaster_caster");
	DepthStencilStateDesc eraseDepthDesc = depthDesc;
	eraseDepthDesc.depthCompare = Comparison::ALWAYS;
	DepthStencilState *eraseDepth = draw->CreateDepthStencilState(eraseDepthDesc);
	PipelineDesc eraseDesc{ Primitive::TRIANGLE_LIST, { casterVs, casterFs }, casterLayout, eraseDepth, blend, raster, &casterUBDesc, casterSamplers };
	erase_ = draw->CreateGraphicsPipeline(eraseDesc, "remaster_erase");
	eraseDepth->Release();
	blur_ = draw->CreateGraphicsPipeline(blurDesc, "remaster_blur");
	// Multiplies the screen by the shader's color, and leaves alpha (stencil on the PSP) alone.
	BlendState *multiply = draw->CreateBlendState({ true, 0x7,
		Draw::BlendFactor::ZERO, Draw::BlendFactor::SRC_COLOR, Draw::BlendOp::ADD, Draw::BlendFactor::ZERO, Draw::BlendFactor::ONE, Draw::BlendOp::ADD });
	static const SamplerDef groundSamplers[] = { { 0, "s_depth" }, { 1, "s_shadow" }, { 2, "s_far" } };
	PipelineDesc groundDesc{ Primitive::TRIANGLE_LIST, { groundVs, groundFs }, blurLayout, noDepth, multiply, raster, &groundUBDesc, groundSamplers };
	ground_ = draw->CreateGraphicsPipeline(groundDesc, "remaster_ground");
	ShaderModule *rollVs = compile(ShaderStage::Vertex, rollVsSource, "remaster_roll_vs");
	ShaderModule *rollFs = compile(ShaderStage::Fragment, rollFsSource, "remaster_roll_fs");
	if (rollVs && rollFs) {
		// Color only: alpha holds the PSP's stencil.
		BlendState *colorOnly = draw->CreateBlendState({ false, 0x7 });
		static const SamplerDef rollSamplers[] = { { 0, "s_color" } };
		PipelineDesc rollDesc{ Primitive::TRIANGLE_LIST, { rollVs, rollFs }, blurLayout, noDepth, colorOnly, raster, &rollUBDesc, rollSamplers };
		roll_ = draw->CreateGraphicsPipeline(rollDesc, "remaster_roll");
		colorOnly->Release();
		ShaderModule *wipeFs = compile(ShaderStage::Fragment, wipeFsSource, "remaster_wipe_fs");
		if (wipeFs) {
			static const SamplerDef wipeSamplers[] = { { 0, "s_old" }, { 1, "s_new" } };
			PipelineDesc wipeDesc{ Primitive::TRIANGLE_LIST, { rollVs, wipeFs }, blurLayout, noDepth, blend, raster, &wipeUBDesc, wipeSamplers };
			wipe_ = draw->CreateGraphicsPipeline(wipeDesc, "remaster_wipe");
			wipeFs->Release();
		}
		rollVs->Release();
		rollFs->Release();
	}
	ShaderModule *dustVs = compile(ShaderStage::Vertex, dustVsSource, "remaster_dust_vs");
	ShaderModule *dustFs = compile(ShaderStage::Fragment, dustFsSource, "remaster_dust_fs");
	if (dustVs && dustFs) {
		BlendState *over = draw->CreateBlendState({ true, 0x7,
			Draw::BlendFactor::SRC_ALPHA, Draw::BlendFactor::ONE_MINUS_SRC_ALPHA, Draw::BlendOp::ADD, Draw::BlendFactor::ZERO, Draw::BlendFactor::ONE, Draw::BlendOp::ADD });
		static const SamplerDef dustSamplers[] = { { 0, "s_depth" }, { 1, "s_color" } };
		PipelineDesc dustDesc{ Primitive::TRIANGLE_LIST, { dustVs, dustFs }, casterLayout, noDepth, over, raster, &dustUBDesc, dustSamplers };
		dust_ = draw->CreateGraphicsPipeline(dustDesc, "remaster_dust");
		over->Release();
		dustVs->Release();
		dustFs->Release();
	}
	ShaderModule *weatherVs = compile(ShaderStage::Vertex, rollVsSource, "remaster_weather_vs");
	ShaderModule *weatherFs = compile(ShaderStage::Fragment, weatherFsSource, "remaster_weather_fs");
	if (weatherVs && weatherFs) {
		BlendState *colorOnly = draw->CreateBlendState({ false, 0x7 });
		static const SamplerDef weatherSamplers[] = { { 0, "s_depth" }, { 1, "s_color" } };
		PipelineDesc weatherDesc{ Primitive::TRIANGLE_LIST, { weatherVs, weatherFs }, blurLayout, noDepth, colorOnly, raster, &weatherUBDesc, weatherSamplers };
		weather_ = draw->CreateGraphicsPipeline(weatherDesc, "remaster_weather");
		colorOnly->Release();
		weatherVs->Release();
		weatherFs->Release();
	}
	ShaderModule *splashVs = compile(ShaderStage::Vertex, splashVsSource, "remaster_splash_vs");
	ShaderModule *splashFs = compile(ShaderStage::Fragment, splashFsSource, "remaster_splash_fs");
	if (splashVs && splashFs) {
		BlendState *over = draw->CreateBlendState({ true, 0x7,
			Draw::BlendFactor::SRC_ALPHA, Draw::BlendFactor::ONE_MINUS_SRC_ALPHA, Draw::BlendOp::ADD, Draw::BlendFactor::ZERO, Draw::BlendFactor::ONE, Draw::BlendOp::ADD });
		static const SamplerDef splashSamplers[] = { { 0, "s_depth" } };
		PipelineDesc splashDesc{ Primitive::TRIANGLE_LIST, { splashVs, splashFs }, casterLayout, noDepth, over, raster, &splashUBDesc, splashSamplers };
		splash_ = draw->CreateGraphicsPipeline(splashDesc, "remaster_splash");
		over->Release();
		splashVs->Release();
		splashFs->Release();
	}
	multiply->Release();
	groundVs->Release();
	groundFs->Release();

	std::string grassVsFull = std::string("#define GRASS_BOX ") + std::to_string((int)GRASS_BOX) + ".0\n" + grassVsSource;
	ShaderModule *grassVs = compile(ShaderStage::Vertex, grassVsFull.c_str(), "remaster_grass_vs");
	ShaderModule *grassFs = compile(ShaderStage::Fragment, grassFsSource, "remaster_grass_fs");
	if (grassVs && grassFs) {
		static const SamplerDef grassSamplers[] = { { 0, "s_depth" }, { 1, "s_color" } };
		BlendState *opaque = draw->CreateBlendState({ false, 0x7 });
		PipelineDesc grassDesc{ Primitive::TRIANGLE_LIST, { grassVs, grassFs }, casterLayout, noDepth, opaque, raster, &grassUBDesc, grassSamplers };
		grass_ = draw->CreateGraphicsPipeline(grassDesc, "remaster_grass");
		opaque->Release();
		grassVs->Release();
		grassFs->Release();
	}

	SamplerStateDesc sampler{};
	sampler.magFilter = TextureFilter::NEAREST;
	sampler.minFilter = TextureFilter::NEAREST;
	sampler.wrapU = TextureAddressMode::CLAMP_TO_EDGE;
	sampler.wrapV = TextureAddressMode::CLAMP_TO_EDGE;
	nearest_ = draw->CreateSamplerState(sampler);
	sampler.wrapU = TextureAddressMode::REPEAT;
	sampler.wrapV = TextureAddressMode::REPEAT;
	repeat_ = draw->CreateSamplerState(sampler);
	sampler.magFilter = TextureFilter::LINEAR;
	sampler.minFilter = TextureFilter::LINEAR;
	sampler.wrapU = TextureAddressMode::CLAMP_TO_EDGE;
	sampler.wrapV = TextureAddressMode::CLAMP_TO_EDGE;
	linear_ = draw->CreateSamplerState(sampler);

	// The pipelines keep what they need.
	casterVs->Release();
	casterFs->Release();
	blurVs->Release();
	blurFs->Release();
	casterLayout->Release();
	blurLayout->Release();
	blend->Release();
	depthWrite->Release();
	noDepth->Release();
	raster->Release();
	return caster_ && erase_ && blur_ && ground_ && dust_ && roll_ && wipe_ && nearest_ && repeat_ && linear_;
}

void RemasterGLES::DeviceLost() {
	g_cameraPullback = 0.0f;
	if (caster_) { caster_->Release(); caster_ = nullptr; }
	if (erase_) { erase_->Release(); erase_ = nullptr; }
	if (weather_) { weather_->Release(); weather_ = nullptr; }
	if (splash_) { splash_->Release(); splash_ = nullptr; }
	if (grass_) { grass_->Release(); grass_ = nullptr; }
	if (grassBuffer_) { grassBuffer_->Release(); grassBuffer_ = nullptr; }
	farValid_ = false;
	if (blur_) { blur_->Release(); blur_ = nullptr; }
	if (ground_) { ground_->Release(); ground_ = nullptr; }
	if (noise_) { noise_->Release(); noise_ = nullptr; }
	if (dust_) { dust_->Release(); dust_ = nullptr; }
	if (roll_) { roll_->Release(); roll_ = nullptr; }
	if (wipe_) { wipe_->Release(); wipe_ = nullptr; }
	if (held_) { held_->Release(); held_ = nullptr; }
	if (out_) { out_->Release(); out_ = nullptr; }
	wipeAt_ = 1.0f;
	shownAddress_ = 0;
	wasMenu_ = false;
	areaDrawn_ = false;
	if (linear_) { linear_->Release(); linear_ = nullptr; }
	casterBatches_.clear();
	if (nearest_) { nearest_->Release(); nearest_ = nullptr; }
	if (repeat_) { repeat_->Release(); repeat_ = nullptr; }
	for (BakedShadow &baked : baked_) {
		if (baked.buffer)
			baked.buffer->Release();
		baked = BakedShadow{};
	}
	shadow_ = nullptr;
	if (modelShadow_) { modelShadow_->Release(); modelShadow_ = nullptr; }
	if (farShadow_) { farShadow_->Release(); farShadow_ = nullptr; }
	modelShadowValid_ = false;
	casters_.clear();
	pieces_.clear();
	tracked_.clear();
	lights_.clear();
	if (copy_) { copy_->Release(); copy_ = nullptr; }
	width_ = height_ = 0;
	bakedMap_ = -1;
	failed_ = false;
}

void RemasterGLES::LoadMaps() {
	g_cameraPullback = 0.0f;
	mapsLoaded_ = true;
	discVersion_ = -1;
	// Each game has its own folder, PSP/SYSTEM/REMASTER/<game id>. Files directly in REMASTER are still read.
	const Path root = GetSysDirectory(DIRECTORY_SYSTEM) / "REMASTER";
	const std::string gameID = g_paramSFO.GetDiscID();
	std::vector<File::FileInfo> files;
	File::GetFilesInDir(root, &files);
	if (!gameID.empty()) {
		File::CreateFullPath(root / gameID);
		std::vector<File::FileInfo> gameFiles;
		File::GetFilesInDir(root / gameID, &gameFiles);
		files.insert(files.end(), gameFiles.begin(), gameFiles.end());
	} else {
		File::CreateFullPath(root);
	}
	for (const File::FileInfo &info : files) {
		if (info.isDirectory || !endsWithNoCase(info.name, ".psp") || info.size > 32 * 1024 * 1024)
			continue;
		std::string data;
		if (!File::ReadBinaryFileToString(info.fullName, &data))
			continue;
		std::unique_ptr<RemasterMap> map(new RemasterMap());
		map->name = info.name;
		if (ParseRemasterMap(std::vector<uint8_t>(data.begin(), data.end()), map.get())) {
			INFO_LOG(Log::G3D, "Remaster: read map %s", info.name.c_str());
			maps_.push_back(std::move(map));
		} else {
			WARN_LOG(Log::G3D, "Remaster: %s is not a ground map", info.name.c_str());
		}
	}
	matches_.assign(maps_.size(), 0);
	const PSPFileInfo envs = pspFileSystem.GetFileInfo(DISC_ENVS);
	generic_ = maps_.empty() && !(envs.exists && envs.type == FILETYPE_DIRECTORY);
	// Test Drive Unlimited: rain under an overcast sky, and a camera that moves like one held by hand.
	driving_ = generic_ && gameID == "ULUS10249";
}

bool RemasterGLES::ActiveMapIs(const char *suffix) const {
	return activeMap_ >= 0 && endsWithNoCase(maps_[activeMap_]->name, std::string(suffix) + ".psp");
}

// Brings the maps in line with the level files the game has opened.
void RemasterGLES::LoadDiscMaps() {
	discVersion_ = g_discLevels.version;
	if (g_discLevels.gameID != g_paramSFO.GetDiscID())
		return;
	auto wanted = [](const std::string &name) {
		for (const std::string &file : g_discLevels.files) {
			if (equalsNoCase(file.substr(file.find_last_of('/') + 1), name))
				return true;
		}
		return false;
	};
	// A level about to be forgotten takes its baked shadow with it. The buffer is used again.
	for (BakedShadow &baked : baked_) {
		for (const auto &map : maps_) {
			if (baked.map == map.get() && map->fromDisc && !wanted(map->name)) {
				baked.map = nullptr;
				baked.used = 0;
			}
		}
	}
	maps_.erase(std::remove_if(maps_.begin(), maps_.end(), [&](const std::unique_ptr<RemasterMap> &map) {
		return map->fromDisc && !wanted(map->name);
	}), maps_.end());
	for (const std::string &file : g_discLevels.files) {
		const std::string name = file.substr(file.find_last_of('/') + 1);
		// A file of the same name in the REMASTER folder (a modded level) takes its place.
		bool have = false;
		for (const auto &map : maps_)
			have = have || equalsNoCase(map->name, name);
		std::vector<u8> data;
		if (have || pspFileSystem.ReadEntireFile(std::string(DISC_ENVS) + "/" + file, data, true, 32 * 1024 * 1024) < 0)
			continue;
		std::unique_ptr<RemasterMap> map(new RemasterMap());
		map->name = name;
		map->fromDisc = true;
		if (ParseRemasterMap(data, map.get())) {
			INFO_LOG(Log::G3D, "Remaster: read %s from the disc", file.c_str());
			g_OSD.Show(OSDType::MESSAGE_INFO, "Remaster: " + name, 3.0f);
			maps_.push_back(std::move(map));
		} else {
			WARN_LOG(Log::G3D, "Remaster: could not read the level in %s", file.c_str());
		}
	}
	// The list changed: recognize the level again.
	activeMap_ = -1;
	roofMap_ = nullptr;
	bakedMap_ = -1;
	matches_.assign(maps_.size(), 0);
}

void RemasterGLES::SunDirection(float out[3]) const {
	const float azimuth = SUN_AZIMUTH * 3.14159265f / 180.0f;
	const float elevation = (ActiveMapIs("in") ? INTERIOR_ELEVATION : SUN_ELEVATION) * 3.14159265f / 180.0f;
	// World up is -Y in this game.
	out[0] = cosf(elevation) * sinf(azimuth);
	out[1] = -sinf(elevation);
	out[2] = cosf(elevation) * cosf(azimuth);
}

static bool IsMenuShade(const void *verts, int stride, int vertexCount);
static bool IsTeamEmblem(const void *verts, int stride, int vertexCount);
static bool IsAreaScreen(const void *verts, int stride, int vertexCount);

void RemasterGLES::OnFlush(Draw::DrawContext *draw, FramebufferManagerCommon *fbman, const void *verts, int stride, int vertexCount) {
	receiver_ = Receiver::NONE;
	liveCaster_ = false;
	const bool enabled = g_Config.bRemaster;
	if (!enabled)
		return;
	if (gstate.isModeClear()) {
		// A depth clear before any real scene: what was collected belongs to an older frame.
		if (generic_ && sceneDraws_ < MIN_SCENE_DRAWS && gstate.isClearModeDepthMask()) {
			casters_.clear();
			casterBatches_.clear();
		}
		return;
	}
	// Depth textures and the shaders need GLES 3.
	if (gl_extensions.IsGLES && !gl_extensions.GLES3)
		return;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	// The game also draws into small off-screen buffers (portraits, map). Only the screen counts.
	if (!vfb || vfb->width < 400)
		return;

	// The pause menu and the scoreboard shown after dying darken the battle first. Only the scoreboard
	// then draws the teams' emblems, which are otherwise part of the score bar.
	if (!generic_ && gstate.isModeThrough()) {
		if (IsMenuShade(verts, stride, vertexCount))
			shadeDrawn_ = true;
		else if (IsTeamEmblem(verts, stride, vertexCount))
			(shadeDrawn_ ? menuDrawn_ : hudDrawn_) = true;
	}

	if (!generic_ && IsAreaScreen(verts, stride, vertexCount))
		areaDrawn_ = true;

	// Some games draw their HUD with an ordinary transform and a flat projection instead.
	if (gstate.isModeThrough() || (generic_ && gstate.projMatrix[11] == 0.0f && !gstate.isDepthTestEnabled())) {
		// First 2D draw over the finished scene: the HUD starts here.
		const bool level = !generic_ && LevelInView();
		if (sceneDraws_ >= (level ? MIN_LEVEL_DRAWS : MIN_SCENE_DRAWS)) {
			// Before the blur, so the shadows soften with what they fall on.
			// Where the camera is, before anything is placed by it.
			if (driving_)
				UpdateDriving();
			if (generic_)
				ApplyLiveShadows(draw, fbman);
			if (driving_) {
				memcpy(carLow_, carLowNow_, sizeof(carLow_));
				memcpy(carHigh_, carHighNow_, sizeof(carHigh_));
				for (int k = 0; k < 3; k++) {
					carLowNow_[k] = 1000.0f;
					carHighNow_[k] = -1000.0f;
				}
				ApplyGrass(draw, fbman);
				ApplyRain(draw, fbman);
			}
			// In space everything is far away, and the blur would swallow the stars.
			// Its distances mean nothing in a game with units of its own.
			bool copied = false;
			if (!generic_ && LevelInView() && !ActiveMapIs("sp"))
				copied = ApplyBlur(draw, fbman);
			// After the blur, which would smear them with what is behind. Space has no air.
			// Rain clears the dust out of the air.
			if ((generic_ && !(driving_ && wet_ > 0.5f)) || AirAround())
				ApplyDust(draw, fbman, copied);
			if (driving_) {
				UpdateHandheld();
				ApplyRoll(draw, fbman);
			}
			// Last, so that everything in the scene banks together. The HUD comes after and stays level.
			if (!generic_) {
				UpdateRoll();
				ApplyRoll(draw, fbman);
			}
			sceneDraws_ = 0;
			// The effects of this frame light the next one.
			SelectLights();
			if (!generic_)
				BakeModelShadows(draw, fbman);
		}
		return;
	}

	const bool identityView = IsIdentityView(gstate.viewMatrix);
	// Shots, flashes and explosions: additive particles with float positions and their own colors.
	if (!generic_ && !identityView && (gstate.vertType & 0x7fffff) == 0x19f && stride == 24 &&
		gstate.isAlphaBlendEnabled() && gstate.getBlendFuncB() == GE_DSTBLEND_FIXB && gstate.getFixB() == 0xffffff) {
		AddGlows((const uint8_t *)verts, vertexCount);
	}
	if (!identityView && gstate.projMatrix[11] != 0.0f) {
		// Remember the main camera and projection.
		sceneDraws_++;
		memcpy(view_, gstate.viewMatrix, sizeof(view_));
		memcpy(proj_, gstate.projMatrix, sizeof(proj_));
		zCenter_ = getFloat24(gstate.viewportzcenter);
		zScale_ = getFloat24(gstate.viewportzscale);
		RememberViewport();
	}
	if (!mapsLoaded_)
		LoadMaps();
	if (discVersion_ != g_discLevels.version)
		LoadDiscMaps();
	if (generic_) {
		OnGenericDraw(identityView);
		return;
	}

	if (!identityView) {
		for (size_t i = 0; i < maps_.size(); i++) {
			if (!maps_[i]->Matches(verts, stride, vertexCount))
				continue;
			if (endsWithNoCase(maps_[i]->name, "sp.psp"))
				spaceFlip_ = gpuStats.totals.numFlips;
			if ((int)i == activeMap_) {
				receiver_ = Receiver::SCENERY;
				// The level in play is being seen: forget stray matches with the others.
				std::fill(matches_.begin(), matches_.end(), 0);
				levelFlip_ = gpuStats.totals.numFlips;
			} else if (++matches_[i] >= MIN_MAP_MATCHES) {
				activeMap_ = (int)i;
				receiver_ = Receiver::SCENERY;
				levelFlip_ = gpuStats.totals.numFlips;
			}
			break;
		}
	} else if (gstate.isLightingEnabled() && (gstate.vertType & (GE_VTYPE_IDX_MASK | GE_VTYPE_WEIGHT_MASK))) {
		// Characters and vehicles: lit models that the game has already placed in camera space, indexed or
		// skinned. The Rebels' bodies are skinned without indices.
		receiver_ = Receiver::MODEL;
	}
	// The game clips the ground near the camera itself, into vertices that no file has. Once the level
	// is known, any lit world geometry within it is scenery. The sky is drawn far outside.
	if (!identityView && receiver_ == Receiver::NONE && activeMap_ >= 0 && IsIdentityView(gstate.worldMatrix) &&
		(gstate.vertType & GE_VTYPE_NRM_MASK) && (gstate.vertType & GE_VTYPE_POS_MASK) == GE_VTYPE_POS_FLOAT &&
		!(gstate.vertType & GE_VTYPE_IDX_MASK) && vertexCount >= 3 &&
		maps_[activeMap_]->Inside(verts, stride) && maps_[activeMap_]->Inside((const uint8_t *)verts + stride, stride)) {
		receiver_ = Receiver::SCENERY;
	}
	if (receiver_ != Receiver::NONE && SunEnabled())
		UpdateShadows(draw, fbman);
}

void RemasterGLES::AddGlows(const uint8_t *verts, int vertexCount) {
	// Each particle is a quad of two triangles: texcoord (8 bytes), pad, color, position.
	for (int first = 0; first + 6 <= vertexCount && glows_.size() < 512; first += 6) {
		Glow glow{};
		uint32_t color;
		memcpy(&color, verts + first * 24 + 8, 4);
		for (int i = 0; i < 6; i++) {
			float pos[3];
			memcpy(pos, verts + (first + i) * 24 + 12, 12);
			for (int k = 0; k < 3; k++) {
				glow.pos[k] += (gstate.worldMatrix[k] * pos[0] + gstate.worldMatrix[3 + k] * pos[1] +
					gstate.worldMatrix[6 + k] * pos[2] + gstate.worldMatrix[9 + k]) / 6.0f;
			}
		}
		const float rgb[3] = { (color & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f, ((color >> 16) & 0xFF) / 255.0f };
		const float high = std::max(rgb[0], std::max(rgb[1], rgb[2]));
		const float low = std::min(rgb[0], std::min(rgb[1], rgb[2]));
		// Colored effects count more than white smoke and spray.
		glow.weight = (color >> 24) / 255.0f * (0.35f + (high - low));
		for (int k = 0; k < 3; k++)
			glow.color[k] = rgb[k] * glow.weight;
		if (glow.weight > 0.02f)
			glows_.push_back(glow);
	}
}

void RemasterGLES::SelectLights() {
	// Merge particles that are close together, then keep the strongest near the camera.
	float camera[3];
	for (int i = 0; i < 3; i++)
		camera[i] = -Dot(&view_[i * 3], &view_[9]);
	std::sort(glows_.begin(), glows_.end(), [](const Glow &a, const Glow &b) { return a.weight > b.weight; });
	std::vector<Glow> merged;
	for (const Glow &glow : glows_) {
		float toCamera[3] = { glow.pos[0] - camera[0], glow.pos[1] - camera[1], glow.pos[2] - camera[2] };
		if (Dot(toCamera, toCamera) > 150.0f * 150.0f)
			continue;
		bool found = false;
		for (Glow &other : merged) {
			const float apart[3] = { glow.pos[0] - other.pos[0], glow.pos[1] - other.pos[1], glow.pos[2] - other.pos[2] };
			if (Dot(apart, apart) < 36.0f) {
				for (int k = 0; k < 3; k++)
					other.color[k] += glow.color[k] * 0.3f;
				other.weight += glow.weight * 0.3f;
				found = true;
				break;
			}
		}
		if (!found)
			merged.push_back(glow);
	}
	// Nearer and brighter first.
	for (Glow &glow : merged) {
		const float toCamera[3] = { glow.pos[0] - camera[0], glow.pos[1] - camera[1], glow.pos[2] - camera[2] };
		glow.weight /= 1.0f + sqrtf(Dot(toCamera, toCamera)) / 30.0f;
	}
	std::sort(merged.begin(), merged.end(), [](const Glow &a, const Glow &b) { return a.weight > b.weight; });

	// Picking the strongest anew each frame makes the lights blink, as the particles animate and there are
	// more lamps than slots. So a light keeps its slot while its effect is there, and changes smoothly.
	std::vector<Glow> next;
	for (Glow light : lights_) {
		auto match = std::find_if(merged.begin(), merged.end(), [&](const Glow &glow) {
			const float apart[3] = { glow.pos[0] - light.pos[0], glow.pos[1] - light.pos[1], glow.pos[2] - light.pos[2] };
			return Dot(apart, apart) < 36.0f;
		});
		if (match != merged.end()) {
			for (int k = 0; k < 3; k++) {
				light.pos[k] += (match->pos[k] - light.pos[k]) * 0.3f;
				// Slowly up, to not blink, and faster down, so that nothing lingers.
				light.color[k] += (match->color[k] - light.color[k]) * (match->color[k] > light.color[k] ? 0.15f : 0.35f);
			}
			light.weight += (match->weight - light.weight) * 0.15f;
			light.missed = 0;
			merged.erase(match);
		} else {
			// Gone, or off screen: hold on for a couple of frames, as particles skip some, then fade out fast.
			light.missed++;
			// Whatever is above full brightness would only delay it.
			const float peak = std::max(1.0f, std::max(light.color[0], std::max(light.color[1], light.color[2])));
			for (int k = 0; k < 3; k++)
				light.color[k] *= light.missed > 2 ? 0.6f / peak : 0.9f;
			light.weight *= 0.7f;
		}
		if (std::max(light.color[0], std::max(light.color[1], light.color[2])) > 0.03f)
			next.push_back(light);
	}
	for (Glow glow : merged) {
		for (int k = 0; k < 3; k++)
			glow.color[k] *= 0.5f;
		if (next.size() < MAX_LIGHTS) {
			next.push_back(glow);
			continue;
		}
		auto weakest = std::min_element(next.begin(), next.end(), [](const Glow &a, const Glow &b) { return a.weight < b.weight; });
		// A clearly stronger effect, such as an explosion, takes over at once.
		if (glow.weight > 2.0f * weakest->weight)
			*weakest = glow;
	}
	lights_ = next;
	glows_.clear();
}

bool RemasterGLES::WantsCaster() const {
	return (receiver_ == Receiver::MODEL || liveCaster_) && g_Config.bRemaster;
}

// The span of vertices a draw uses, so that each can be transformed once however many triangles share it.
static void VertexRange(const u16 *indices, int count, int *lower, int *upper) {
	*lower = 0;
	*upper = count - 1;
	if (!indices)
		return;
	*lower = *upper = indices[0];
	for (int i = 1; i < count; i++) {
		*lower = std::min(*lower, (int)indices[i]);
		*upper = std::max(*upper, (int)indices[i]);
	}
}

// Which square of ground a position is over, or one of its neighbors.
static uint64_t FootCell(float x, float z, int dx, int dz) {
	const uint32_t cellX = (uint32_t)((int)floorf(x / 1.2f) + dx), cellZ = (uint32_t)((int)floorf(z / 1.2f) + dz);
	return ((uint64_t)cellX << 32) | cellZ;
}

void RemasterGLES::AddCaster(GEPrimitiveType prim, const u8 *positions, const u8 *uvs, int stride, const u16 *indices, int count, GLRTexture *texture) {
	if (liveCaster_) {
		AddLiveCaster(prim, positions, uvs, stride, indices, count, texture);
		return;
	}
	if ((prim != GE_PRIM_TRIANGLES && prim != GE_PRIM_TRIANGLE_STRIP) || count < 3)
		return;
	const bool strip = prim == GE_PRIM_TRIANGLE_STRIP;
	const float *w = gstate.worldMatrix;
	int lower, upper;
	VertexRange(indices, count, &lower, &upper);
	scratch_.resize((size_t)(upper - lower + 1) * 5);
	for (int i = lower; i <= upper; i++) {
		float p[3], camera[3];
		memcpy(p, positions + (size_t)i * stride, 12);
		for (int k = 0; k < 3; k++)
			camera[k] = w[k] * p[0] + w[3 + k] * p[1] + w[6 + k] * p[2] + w[9 + k] - view_[9 + k];
		// Undo the camera: view = R * world + t.
		float *out = &scratch_[(size_t)(i - lower) * 5];
		for (int k = 0; k < 3; k++)
			out[k] = Dot(&view_[k * 3], camera);
		out[3] = out[4] = 0.0f;
	}
	const size_t drawStart = casters_.size();
	for (int first = 0; first + 3 <= count && casters_.size() < MAX_CASTER_FLOATS; first += strip ? 1 : 3) {
		const float *corners[3];
		for (int corner = 0; corner < 3; corner++)
			corners[corner] = &scratch_[(size_t)((indices ? indices[first + corner] : first + corner) - lower) * 5];
		// Strips are joined up with empty triangles.
		if (corners[0] == corners[1] || corners[1] == corners[2] || corners[0] == corners[2])
			continue;
		// Some draws leave stray corners far away; one such triangle would shade half the level.
		bool stray = false;
		for (int corner = 0; corner < 3; corner++) {
			const float *a = corners[corner], *b = corners[(corner + 1) % 3];
			const float edge[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
			stray = stray || Dot(edge, edge) > 35.0f * 35.0f;
		}
		if (stray)
			continue;
		const size_t at = casters_.size();
		casters_.resize(at + 15);
		for (int corner = 0; corner < 3; corner++)
			memcpy(&casters_[at + corner * 5], corners[corner], 5 * sizeof(float));
	}
	if (casters_.size() > drawStart) {
		float sum[3]{}, lo[3], hi[3];
		for (int k = 0; k < 3; k++)
			lo[k] = hi[k] = casters_[drawStart + k];
		for (size_t i = drawStart; i < casters_.size(); i += 5) {
			for (int k = 0; k < 3; k++) {
				const float value = casters_[i + k];
				sum[k] += value;
				lo[k] = std::min(lo[k], value);
				hi[k] = std::max(hi[k], value);
			}
		}
		for (int k = 0; k < 3; k++)
			modelCenter_[k] = sum[k] * 5.0f / (float)(casters_.size() - drawStart);
		Piece piece{};
		piece.key = (uint32_t)count * 2654435761u ^ gstate.getTextureAddress(0) ^ (gstate.vertType << 7);
		memcpy(piece.center, modelCenter_, sizeof(piece.center));
		piece.first = drawStart;
		piece.end = casters_.size();
		piece.texture = gstate.getTextureAddress(0);
		for (int k = 0; k < 3; k++) {
			if (hi[k] - lo[k] > VEHICLE_WIDTH && hi[k] - lo[k] < 40.0f)
				piece.large = true;
		}
		pieces_.push_back(std::move(piece));
		// Remember where the wide pieces are: those belong to vehicles, which take less dust.
		const float extent = std::max(hi[0] - lo[0], hi[2] - lo[2]);
		// Far wider than any vehicle is a draw with stray corners.
		if (extent > VEHICLE_WIDTH && extent < 40.0f && SkinKind() == 2) {
			uint64_t last = 0;
			bool any = false;
			for (size_t i = drawStart; i < casters_.size(); i += 5) {
				const uint64_t cell = FootCell(casters_[i], casters_[i + 2], 0, 0);
				if (!any || cell != last)
					wideNext_.insert(cell);
				last = cell;
				any = true;
			}
		}
	}
}

// A render pass clear does nothing to depth if the last draw had depth writes off, so draw over it instead.
void RemasterGLES::EraseShadowMap(Draw::DrawContext *draw) {
	static const float triangle[] = {
		0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
		2.0f, 0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 2.0f, 1.0f, 0.0f, 0.0f,
	};
	CasterUB ub{};
	ub.light[0] = ub.light[5] = ub.light[10] = ub.light[15] = 1.0f;
	draw->BindPipeline(erase_);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->DrawUP(triangle, 3);
}

void RemasterGLES::SunAxes(float right[3], float up[3], float sun[3]) const {
	SunDirection(sun);
	const float ref[3] = { 0.0f, 0.0f, 1.0f };
	const float alt[3] = { 1.0f, 0.0f, 0.0f };
	const float *a = std::fabs(sun[2]) < 0.99f ? ref : alt;
	right[0] = sun[1] * a[2] - sun[2] * a[1];
	right[1] = sun[2] * a[0] - sun[0] * a[2];
	right[2] = sun[0] * a[1] - sun[1] * a[0];
	Normalize(right);
	up[0] = sun[1] * right[2] - sun[2] * right[1];
	up[1] = sun[2] * right[0] - sun[0] * right[2];
	up[2] = sun[0] * right[1] - sun[1] * right[0];
}

// World position to shadow map coordinates and depth, for the box lo..hi along the sun's axes.
void RemasterGLES::SetLightView(const float lo[3], const float hi[3], const float *const axes[3], float out[16]) const {
	memset(out, 0, sizeof(float) * 16);
	for (int axis = 0; axis < 3; axis++) {
		const float range = std::max(1.0f, hi[axis] - lo[axis]);
		// Depth grows away from the sun.
		const float sign = axis == 2 ? -1.0f : 1.0f;
		for (int col = 0; col < 3; col++)
			out[col * 4 + axis] = sign * axes[axis][col] / range;
		out[12 + axis] = axis == 2 ? hi[2] / range : -lo[axis] / range;
	}
	out[15] = 1.0f;
}

bool RemasterGLES::OnScreen(const float *position) const {
	float v[3];
	for (int k = 0; k < 3; k++)
		v[k] = view_[k] * position[0] + view_[3 + k] * position[1] + view_[6 + k] * position[2] + view_[9 + k];
	const float w = proj_[11] * v[2];
	if (w < 0.5f)
		return false;
	const float x = (proj_[0] * v[0] + proj_[8] * v[2]) / w, y = (proj_[5] * v[1] + proj_[9] * v[2]) / w;
	// Well inside: what is there and was not drawn is gone.
	return std::fabs(x) < 0.85f && std::fabs(y) < 0.85f;
}

// Pairs this frame's model draws with the last one's. What appeared grows in, what is gone fades out.
void RemasterGLES::FadePieces(const std::vector<float> &casters) {
	const double now = time_now_d();
	const float step = (float)(std::min(now - fadeTime_, 0.1) / SHADOW_FADE_SECONDS);
	fadeTime_ = now;

	std::vector<bool> taken(tracked_.size()), matched(pieces_.size());
	std::vector<std::pair<size_t, size_t>> pairs;  // Then and now.
	// First the same mesh nearby. Then anything right there, such as another level of detail.
	for (int pass = 0; pass < 2; pass++) {
		for (size_t i = 0; i < pieces_.size(); i++) {
			if (matched[i])
				continue;
			Piece &piece = pieces_[i];
			float best = pass == 0 ? 4.0f * 4.0f : 1.5f * 1.5f;
			int found = -1;
			for (size_t j = 0; j < tracked_.size(); j++) {
				if (taken[j] || (pass == 0 && tracked_[j].key != piece.key))
					continue;
				const float d[3] = { tracked_[j].center[0] - piece.center[0], tracked_[j].center[1] - piece.center[1], tracked_[j].center[2] - piece.center[2] };
				if (Dot(d, d) < best) {
					best = Dot(d, d);
					found = (int)j;
				}
			}
			if (found >= 0) {
				taken[found] = true;
				matched[i] = true;
				piece.shown = tracked_[found].shown;
				pairs.emplace_back((size_t)found, i);
			}
		}
	}
	// The game leaves out the pieces of a vehicle that are out of view. While others of it are still
	// drawn, those left out move along with them.
	std::vector<Piece> held;
	for (size_t j = 0; j < tracked_.size(); j++) {
		Piece &old = tracked_[j];
		if (taken[j] || old.shown < 1.0f || old.held > MAX_HELD_SECONDS || OnScreen(old.center))
			continue;
		bool vehicle = old.large;
		std::vector<std::pair<const float *, const float *>> moves;
		float from[3]{}, to[3]{};
		for (const auto &pair : pairs) {
			const Piece &was = tracked_[pair.first];
			const float d[3] = { was.center[0] - old.center[0], was.center[1] - old.center[1], was.center[2] - old.center[2] };
			if (was.texture != old.texture || Dot(d, d) > VEHICLE_REACH * VEHICLE_REACH)
				continue;
			const Piece &is = pieces_[pair.second];
			vehicle = vehicle || is.large;
			moves.emplace_back(was.center, is.center);
			for (int k = 0; k < 3; k++) {
				from[k] += was.center[k];
				to[k] += is.center[k];
			}
		}
		if (!vehicle || moves.empty())
			continue;
		for (int k = 0; k < 3; k++) {
			from[k] /= (float)moves.size();
			to[k] /= (float)moves.size();
		}
		// How it turned about the vertical. Two pieces or fewer say too little about that.
		float angle = 0.0f;
		if (moves.size() > 2) {
			float along = 0.0f, across = 0.0f;
			for (const auto &move : moves) {
				const float ax = move.first[0] - from[0], az = move.first[2] - from[2];
				const float bx = move.second[0] - to[0], bz = move.second[2] - to[2];
				along += ax * bx + az * bz;
				across += ax * bz - az * bx;
			}
			angle = std::max(-0.05f, std::min(atan2f(across, along), 0.05f));
		}
		const float cosine = cosf(angle), sine = sinf(angle);
		auto move = [&](float *p) {
			const float x = p[0] - from[0], z = p[2] - from[2];
			p[0] = to[0] + cosine * x - sine * z;
			p[1] += to[1] - from[1];
			p[2] = to[2] + sine * x + cosine * z;
		};
		move(old.center);
		for (size_t i = 0; i + 5 <= old.triangles.size(); i += 5)
			move(&old.triangles[i]);
		old.held += step * SHADOW_FADE_SECONDS;
		taken[j] = true;
		held.push_back(std::move(old));
	}
	// Hand each piece the memory its predecessor used.
	for (const auto &pair : pairs)
		pieces_[pair.second].triangles.swap(tracked_[pair.first].triangles);
	for (Piece &piece : pieces_) {
		piece.shown = std::min(1.0f, piece.shown + step);
		piece.triangles.assign(casters.begin() + piece.first, casters.begin() + piece.end);
	}
	for (size_t j = 0; j < tracked_.size(); j++) {
		if (taken[j])
			continue;
		tracked_[j].shown -= step;
		if (tracked_[j].shown > 0.0f)
			pieces_.push_back(std::move(tracked_[j]));
	}
	for (Piece &piece : held)
		pieces_.push_back(std::move(piece));
	tracked_.swap(pieces_);
	pieces_.clear();
}

// Outdoors models cast away from the sun. Indoors a sun high overhead would hide the shadow under the
// feet, so it comes in at a slant of its own, from the sun's side.
void RemasterGLES::AimModelShadows(float right[3], float up[3], float sun[3]) {
	SunAxes(right, up, sun);
	indoors_ = ActiveMapIs("in");
	if (!indoors_ && LevelInView() && ActiveMapIs("gr")) {
		roofMap_ = maps_[activeMap_].get();
		// The player, the camera and halfway between: any one of them alone may be in a doorway or look out of a window.
		int covered = 0;
		for (int step = 0; step < 3; step++) {
			float point[3];
			for (int i = 0; i < 3; i++)
				point[i] = -Dot(&view_[i * 3], &view_[9]) - view_[i * 3 + 2] * 3.5f * step;
			covered += Sheltered(point) ? 1 : 0;
		}
		indoors_ = covered >= 2;
	}

	float target[3] = { sun[0], sun[1], sun[2] };
	if (indoors_) {
		const float elevation = 0.87f;
		float x = sun[0], z = sun[2];
		if (x * x + z * z < 0.000001f)
			x = 1.0f;
		const float length = sqrtf(x * x + z * z);
		target[0] = x / length * cosf(elevation);
		target[1] = -sinf(elevation);  // Up is -Y.
		target[2] = z / length * cosf(elevation);
	}

	// Turn there over about half a second.
	const double now = time_now_d();
	const float step = modelSunTime_ == 0.0 ? 1.0f : (float)std::min(1.0, (now - modelSunTime_) * 3.0);
	modelSunTime_ = now;
	for (int i = 0; i < 3; i++)
		modelSun_[i] += (target[i] - modelSun_[i]) * step;
	Normalize(modelSun_);
	memcpy(sun, modelSun_, sizeof(modelSun_));
	const float ref[3] = { 0.0f, 0.0f, 1.0f };
	const float alt[3] = { 1.0f, 0.0f, 0.0f };
	const float *a = std::fabs(sun[2]) < 0.99f ? ref : alt;
	right[0] = sun[1] * a[2] - sun[2] * a[1];
	right[1] = sun[2] * a[0] - sun[0] * a[2];
	right[2] = sun[0] * a[1] - sun[1] * a[0];
	Normalize(right);
	up[0] = sun[1] * right[2] - sun[2] * right[1];
	up[1] = sun[2] * right[0] - sun[0] * right[2];
	up[2] = sun[0] * right[1] - sun[1] * right[0];
}

void RemasterGLES::BakeModelShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	modelShadowValid_ = false;
	std::vector<float> &casters = frameCasters_;
	casters.swap(casters_);
	casters_.clear();
	feet_.clear();
	wide_.swap(wideNext_);
	wideNext_.clear();
	if (SkinKind() != 0) {
		// Neighboring corners mostly share a square: only look it up when it changes.
		uint64_t last = 0;
		float *lowest = nullptr;
		for (size_t i = 0; i + 5 <= casters.size(); i += 5) {
			// Up is -Y.
			const uint64_t cell = FootCell(casters[i], casters[i + 2], 0, 0);
			if (!lowest || cell != last) {
				lowest = &feet_.emplace(cell, -casters[i + 1]).first->second;
				last = cell;
			}
			*lowest = std::min(*lowest, -casters[i + 1]);
		}
	}
	FadePieces(casters);
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (tracked_.empty() || failed_ || !vfb || !vfb->fbo)
		return;
	if (!caster_ && !CreateObjects(draw)) {
		failed_ = true;
		return;
	}
	if (!modelShadow_)
		modelShadow_ = draw->CreateFramebuffer({ MODEL_SHADOW_SIZE, MODEL_SHADOW_SIZE, 1, 1, 0, true, "remaster_models" });
	if (!modelShadow_)
		return;

	float right[3], up[3], sun[3];
	AimModelShadows(right, up, sun);
	// Center the box some way ahead of the camera, which looks along -Z of the view.
	float center[3];
	for (int i = 0; i < 3; i++)
		center[i] = -Dot(&view_[i * 3], &view_[9]) - view_[i * 3 + 2] * MODEL_SHADOW_AREA * 0.1f;
	const float *axes[3] = { right, up, sun };
	// The box stays where it is until the player has gone some way, rather than sliding with the camera.
	float way = 0.0f;
	for (int i = 0; i < 3; i++)
		way += (center[i] - boxAnchor_[i]) * (center[i] - boxAnchor_[i]);
	if (way > MODEL_KEEP_DISTANCE * MODEL_KEEP_DISTANCE)
		memcpy(boxAnchor_, center, sizeof(boxAnchor_));
	else
		memcpy(center, boxAnchor_, sizeof(center));
	const float half[3] = { MODEL_SHADOW_AREA * 0.5f, MODEL_SHADOW_AREA * 0.5f, 80.0f };
	float lo[3], hi[3];
	for (int k = 0; k < 3; k++) {
		// Move in whole texels, so shadow edges do not crawl as the camera moves.
		const float texel = MODEL_SHADOW_AREA / MODEL_SHADOW_SIZE;
		const float c = floorf(Dot(center, axes[k]) / texel) * texel;
		lo[k] = c - half[k];
		hi[k] = c + half[k];
	}
	CasterUB ub{};
	SetLightView(lo, hi, axes, ub.light);
	memcpy(modelMatrix_, ub.light, sizeof(modelMatrix_));
	modelRange_ = hi[2] - lo[2];

	draw->BindFramebufferAsRenderTarget(modelShadow_, { RPAction::CLEAR, RPAction::CLEAR, RPAction::CLEAR, 0, 1.0f }, "remaster_models");
	Viewport viewport{ 0.0f, 0.0f, (float)MODEL_SHADOW_SIZE, (float)MODEL_SHADOW_SIZE, 0.0f, 1.0f };
	draw->SetViewport(viewport);
	draw->SetScissorRect(0, 0, MODEL_SHADOW_SIZE, MODEL_SHADOW_SIZE);
	EraseShadowMap(draw);
	draw->BindPipeline(caster_);
	draw->BindSamplerStates(0, 1, &repeat_);
	// Everything that is fully there goes in one batch, then each fading piece by itself.
	std::vector<float> &solid = solid_;
	solid.clear();
	for (const Piece &piece : tracked_) {
		if (piece.shown >= 1.0f)
			solid.insert(solid.end(), piece.triangles.begin(), piece.triangles.end());
	}
	auto drawTriangles = [&](const std::vector<float> &triangles, float hidden) {
		ub.alphaTest[1] = hidden;
		draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
		const size_t vertices = triangles.size() / 5;
		for (size_t first = 0; first < vertices; first += 6000)
			draw->DrawUP(&triangles[first * 5], (int)std::min(vertices - first, (size_t)6000));
	};
	drawTriangles(solid, 0.0f);
	for (const Piece &piece : tracked_) {
		if (piece.shown < 1.0f)
			drawTriangles(piece.triangles, 1.0f - piece.shown);
	}

	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster model shadows");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	modelShadowValid_ = true;
}

void RemasterGLES::UpdateShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	if (activeMap_ < 0 || failed_)
		return;
	if (bakedMap_ == activeMap_)
		return;
	const RemasterMap *map = maps_[activeMap_].get();
	// Going in and out of places must not bake them again each time, which shows as a stutter.
	auto use = [&](BakedShadow &baked) {
		baked.used = ++bakedUses_;
		shadow_ = baked.buffer;
		memcpy(lightMatrix_, baked.matrix, sizeof(lightMatrix_));
		shadowRange_ = baked.range;
		bakedMap_ = activeMap_;
	};
	for (BakedShadow &baked : baked_) {
		if (baked.map == map) {
			use(baked);
			return;
		}
	}
	// Only while the scene is being drawn to the screen, so it can be bound again afterwards.
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (!vfb || !vfb->fbo)
		return;
	if (!caster_ && !CreateObjects(draw)) {
		failed_ = true;
		return;
	}
	// A new buffer while there is room, else the one not looked at for the longest.
	BakedShadow *slot = &baked_[0];
	for (BakedShadow &baked : baked_) {
		if (baked.used < slot->used)
			slot = &baked;
	}
	if (!slot->buffer)
		slot->buffer = draw->CreateFramebuffer({ SHADOW_MAP_SIZE, SHADOW_MAP_SIZE, 1, 1, 0, true, "remaster_shadow" });
	shadow_ = slot->buffer;
	slot->map = nullptr;
	if (!shadow_ || !BakeShadowMap(draw, *map)) {
		failed_ = true;
		return;
	}
	slot->map = map;
	memcpy(slot->matrix, lightMatrix_, sizeof(slot->matrix));
	slot->range = shadowRange_;
	use(*slot);

	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster shadows");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
}

bool RemasterGLES::BakeShadowMap(Draw::DrawContext *draw, const RemasterMap &map) {
	using namespace Draw;
	// An orthographic view from the sun, fitted around the level.
	float sun[3], right[3], up[3];
	SunAxes(right, up, sun);
	const float *axes[3] = { right, up, sun };

	size_t total = 0;
	for (const RemasterMapBatch &batch : map.batches)
		total += batch.vertices.size() / 5;
	std::vector<float> values[3];
	for (int k = 0; k < 3; k++)
		values[k].reserve(total);
	for (const RemasterMapBatch &batch : map.batches) {
		for (size_t i = 0; i + 5 <= batch.vertices.size(); i += 5) {
			for (int k = 0; k < 3; k++)
				values[k].push_back(Dot(&batch.vertices[i], axes[k]));
		}
	}
	if (values[0].empty())
		return false;
	float lo[3], hi[3];
	for (int k = 0; k < 3; k++) {
		// Leave out stray far away pieces, which would waste resolution.
		const size_t cut = k == 2 ? 0 : values[k].size() / 200;
		// Only those two values are needed: sorting them all made the frame stutter.
		std::nth_element(values[k].begin(), values[k].begin() + cut, values[k].end());
		lo[k] = values[k][cut] - 2.0f;
		std::nth_element(values[k].begin(), values[k].end() - 1 - cut, values[k].end());
		hi[k] = values[k][values[k].size() - 1 - cut] + 2.0f;
	}

	CasterUB ub{};
	SetLightView(lo, hi, axes, ub.light);
	memcpy(lightMatrix_, ub.light, sizeof(lightMatrix_));
	shadowRange_ = std::max(1.0f, hi[2] - lo[2]);

	std::vector<Texture *> textures(map.textures.size(), nullptr);
	const int size = shadow_->Width();
	draw->BindFramebufferAsRenderTarget(shadow_, { RPAction::CLEAR, RPAction::CLEAR, RPAction::CLEAR, 0, 1.0f }, "remaster_shadow");
	Viewport viewport{ 0.0f, 0.0f, (float)size, (float)size, 0.0f, 1.0f };
	draw->SetViewport(viewport);
	draw->SetScissorRect(0, 0, size, size);
	EraseShadowMap(draw);
	draw->BindPipeline(caster_);
	draw->BindSamplerStates(0, 1, &repeat_);
	for (const RemasterMapBatch &batch : map.batches) {
		ub.alphaTest[0] = 0.0f;
		if (batch.alphaTest && batch.texture >= 0 && batch.texture < (int)map.textures.size()) {
			const RemasterMapTexture &source = map.textures[batch.texture];
			if (!textures[batch.texture]) {
				TextureDesc desc{};
				desc.type = TextureType::LINEAR2D;
				desc.format = DataFormat::R8G8B8A8_UNORM;
				desc.width = source.width;
				desc.height = source.height;
				desc.depth = 1;
				desc.mipLevels = 1;
				desc.tag = "remaster_map";
				desc.initData.push_back(source.rgba.data());
				textures[batch.texture] = draw->CreateTexture(desc);
			}
			if (textures[batch.texture]) {
				draw->BindTexture(0, textures[batch.texture]);
				ub.alphaTest[0] = 96.0f / 255.0f;
			}
		}
		draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
		// In pieces, to keep each upload small.
		const size_t vertices = batch.vertices.size() / 5;
		for (size_t first = 0; first < vertices; first += 6000) {
			const int count = (int)std::min(vertices - first, (size_t)6000);
			draw->DrawUP(&batch.vertices[first * 5], count);
		}
	}
	draw->BindTexture(0, nullptr);
	for (Texture *texture : textures) {
		if (texture)
			texture->Release();
	}
	return true;
}

void RemasterGLES::ApplyUniforms(Draw::DrawContext *draw, GLRenderManager *render, LinkedShader *program) {
	ApplySkin(draw, render, program);

	float look[4]{};
	float extra[4]{};
	if (receiver_ == Receiver::NONE) {
		// Without level files: texture relief on what is solid, textured and not a cut-out like leaves.
		if (generic_ && liveCaster_ && gstate.isTextureMapEnabled() && gstate.getUVGenMode() == GE_TEXMAP_TEXTURE_COORDS &&
			(!gstate.isAlphaTestEnabled() || gstate_c.textureSolidAlpha)) {
			extra[0] = LIVE_RELIEF * 0.005f;
			extra[2] = 1.0f;
			const float sun[4] = { liveSun_[0], liveSun_[1], liveSun_[2], LIVE_RELIEF_REACH };
			render->SetUniformF(&program->u_remViewSun, 4, sun);
		}
		render->SetUniformF(&program->u_remLook, 4, look);
		render->SetUniformF(&program->u_remExtra, 4, extra);
		return;
	}

	float sun[3];
	SunDirection(sun);
	float matrix[16];
	// The sun as the camera sees it, and as the vertex shader's normals do (world space, or camera space for models).
	float viewSun[4]{};
	for (int i = 0; i < 3; i++)
		viewSun[i] = sun[0] * view_[i] + sun[1] * view_[3 + i] + sun[2] * view_[6 + i];

	const bool on = g_Config.bRemaster;
	float lightPos[16]{};
	float lightCol[16]{};
	int count = 0;
	if (on) {
		for (const Glow &glow : lights_) {
			for (int i = 0; i < 3; i++)
				lightPos[count * 4 + i] = glow.pos[0] * view_[i] + glow.pos[1] * view_[3 + i] + glow.pos[2] * view_[6 + i] + view_[9 + i];
			lightPos[count * 4 + 3] = (float)LIGHT_RADIUS;
			// Cap the brightness, keeping the hue.
			const float peak = std::max(1.0f, std::max(glow.color[0], std::max(glow.color[1], glow.color[2])));
			for (int i = 0; i < 3; i++)
				lightCol[count * 4 + i] = glow.color[i] / peak * LIGHTS * 0.01f;
			count++;
		}
	}
	extra[0] = on && receiver_ == Receiver::SCENERY ? RELIEF * 0.005f : 0.0f;
	extra[1] = (float)count;
	extra[2] = extra[0] > 0.0f || count > 0 ? 1.0f : 0.0f;
	// Grass and leaves: cut-out scenery, many layers deep on screen. Light it per vertex, without relief.
	if (receiver_ == Receiver::SCENERY && gstate.isAlphaTestEnabled() && !gstate.isAlphaBlendEnabled()) {
		extra[0] = 0.0f;
		extra[2] = 0.0f;
		extra[3] = 1.0f;
	}
	render->SetUniformF(&program->u_remExtra, 4, extra);
	render->SetUniformF(&program->u_remViewSun, 4, viewSun);
	if (count > 0) {
		render->SetUniformM4x4(&program->u_remLightPos, lightPos);
		render->SetUniformM4x4(&program->u_remLightCol, lightCol);
	}

	if (!SunEnabled() || !shadow_ || bakedMap_ != activeMap_ || bakedMap_ < 0) {
		render->SetUniformF(&program->u_remLook, 4, look);
		return;
	}

	float sunDir[4]{};
	if (receiver_ == Receiver::SCENERY) {
		memcpy(matrix, lightMatrix_, sizeof(matrix));
		memcpy(sunDir, sun, sizeof(sun));
	} else {
		// Models are in camera space: undo the camera first. view = R * world + t.
		float inverse[16]{};
		for (int row = 0; row < 3; row++) {
			const float *axis = &view_[row * 3];
			for (int col = 0; col < 3; col++)
				inverse[col * 4 + row] = axis[col];
			inverse[12 + row] = -Dot(axis, &view_[9]);
		}
		inverse[15] = 1.0f;
		for (int col = 0; col < 4; col++) {
			for (int row = 0; row < 4; row++) {
				float value = 0.0f;
				for (int k = 0; k < 4; k++)
					value += lightMatrix_[k * 4 + row] * inverse[col * 4 + k];
				matrix[col * 4 + row] = value;
			}
		}
		memcpy(sunDir, viewSun, sizeof(sunDir));
	}

	const bool interior = ActiveMapIs("in");
	const float strength[4] = {
		interior ? 0.0f : SUN_SHADOW * 0.01f,
		interior ? 0.0f : SUN_LIGHT * 0.01f,
		(float)SHADOW_DISTANCE,
		(0.5f + SHADOW_SOFTNESS * 0.03f) / (float)SHADOW_MAP_SIZE,
	};
	// Bias in world units, turned into shadow map depth.
	look[0] = (0.05f + SHADOW_BIAS * 0.01f) / shadowRange_;
	// Sunlight in space has no atmosphere to colour it.
	look[1] = ActiveMapIs("sp") ? 0.0f : SUN_WARMTH * 0.01f;
	look[2] = SHADOW_TINT * 0.01f;
	look[3] = 1.0f;
	float dyn[4]{};
	if (modelShadowValid_) {
		// Camera space to the model shadow map: undo the camera, then look from the sun.
		float inverse[16]{};
		for (int row = 0; row < 3; row++) {
			const float *axis = &view_[row * 3];
			for (int col = 0; col < 3; col++)
				inverse[col * 4 + row] = axis[col];
			inverse[12 + row] = -Dot(axis, &view_[9]);
		}
		inverse[15] = 1.0f;
		float fromView[16];
		for (int col = 0; col < 4; col++) {
			for (int row = 0; row < 4; row++) {
				float value = 0.0f;
				for (int k = 0; k < 4; k++)
					value += modelMatrix_[k * 4 + row] * inverse[col * 4 + k];
				fromView[col * 4 + row] = value;
			}
		}
		dyn[0] = MODEL_SHADOW * 0.01f;
		// Models shadow themselves too, and need more slack than the ground.
		dyn[1] = (receiver_ == Receiver::MODEL ? 0.35f : 0.1f) / modelRange_;
		dyn[2] = 1.0f / MODEL_SHADOW_SIZE;
		// Under a roof the floor is already in the level's shade: let models still darken it some.
		dyn[3] = indoors_ && !ActiveMapIs("in") ? 0.4f : 0.0f;
		render->SetUniformM4x4(&program->u_remDynMat, fromView);
		GLRFramebuffer *models = (GLRFramebuffer *)draw->GetNativeObject(Draw::NativeObject::FRAMEBUFFER, modelShadow_);
		render->BindFramebufferAsTexture(models, MODEL_SHADOW_SLOT, GL_DEPTH_BUFFER_BIT);
		render->SetTextureSampler(MODEL_SHADOW_SLOT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_LINEAR, GL_LINEAR, 0.0f);
		render->SetTextureDepthCompare(MODEL_SHADOW_SLOT);
	}
	render->SetUniformF(&program->u_remDyn, 4, dyn);
	render->SetUniformM4x4(&program->u_remShadowMat, matrix);
	render->SetUniformF(&program->u_remSunDir, 4, sunDir);
	render->SetUniformF(&program->u_remSun, 4, strength);
	render->SetUniformF(&program->u_remLook, 4, look);
	// Straight to the render manager: thin3d itself only tracks a few texture units.
	GLRFramebuffer *shadow = (GLRFramebuffer *)draw->GetNativeObject(Draw::NativeObject::FRAMEBUFFER, shadow_);
	render->BindFramebufferAsTexture(shadow, SHADOW_SLOT, GL_DEPTH_BUFFER_BIT);
	render->SetTextureSampler(SHADOW_SLOT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_LINEAR, GL_LINEAR, 0.0f);
	render->SetTextureDepthCompare(SHADOW_SLOT);
}

bool RemasterGLES::ApplyBlur(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	if (failed_)
		return false;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (!vfb || !vfb->fbo || zScale_ == 0.0f)
		return false;
	if (!blur_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}

	int w, h;
	float scale;
	if (!PrepareCopy(draw, vfb, &w, &h, &scale))
		return false;

	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_color");
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::DEPTH_BIT, FB_BLIT_NEAREST, "remaster_depth");

	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);

	BlurUB ub{};
	ub.zrow[0] = proj_[10]; ub.zrow[1] = proj_[14]; ub.zrow[2] = proj_[11]; ub.zrow[3] = proj_[15];
	ub.vpz[0] = zCenter_; ub.vpz[1] = zScale_; ub.vpz[2] = regionH; ub.vpz[3] = DOF * 0.01f;
	ub.region[0] = regionW / w; ub.region[1] = regionH / h; ub.region[2] = 1.0f / w; ub.region[3] = 1.0f / h;
	ub.range[0] = (float)DOF_DISTANCE;
	ub.range[1] = ub.range[0] * 4.0f;

	// One triangle covering the used part of the buffer.
	static const float triangle[] = {
		-1.0f, -1.0f, 0.0f, 0.0f,
		 3.0f, -1.0f, 2.0f, 0.0f,
		-1.0f,  3.0f, 0.0f, 2.0f,
	};
	Viewport viewport{ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f };
	draw->BindFramebufferAsRenderTarget(vfb->fbo, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, "remaster_blur");
	draw->SetViewport(viewport);
	draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
	draw->BindPipeline(blur_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
	draw->BindFramebufferAsTexture(copy_, 1, Aspect::COLOR_BIT, 0);
	SamplerState *samplers[2] = { nearest_, nearest_ };
	draw->BindSamplerStates(0, 2, samplers);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->DrawUP(triangle, 3);

	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster blur");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}

// On foot the camera follows close behind the player, whose parts sit in the middle of the view. How fast
// they move across it is how fast the player strafes; turning the camera around them does not count.
void RemasterGLES::UpdateRoll() {
	// The game's clock: frames do not reach the screen evenly, but the game moves evenly between them.
	const double now = CoreTiming::GetGlobalTimeUs() * 0.000001;
	const float dt = (float)std::max(0.0, std::min(now - rollTime_, 0.1));
	rollTime_ = now;

	std::vector<const float *> parts;
	const float *closest = nullptr;
	float closestDepth = 1000.0f;
	bool vehicle = false;
	if (LevelInView() && !ActiveMapIs("sp")) {
		for (const Piece &piece : pieces_) {
			float camera[3];
			for (int k = 0; k < 3; k++)
				camera[k] = view_[k] * piece.center[0] + view_[3 + k] * piece.center[1] + view_[6 + k] * piece.center[2] + view_[9 + k];
			if (piece.large) {
				// Something big right ahead: riding it, or too close to tell.
				vehicle = vehicle || (std::fabs(camera[0]) < 2.0f && camera[2] < -2.0f && camera[2] > -12.0f);
			} else if (std::fabs(camera[0]) < 0.8f && camera[1] > -2.2f && camera[1] < 0.8f && camera[2] < -2.0f && camera[2] > -8.5f) {
				parts.push_back(piece.center);
				if (-camera[2] < closestDepth) {
					closestDepth = -camera[2];
					closest = piece.center;
				}
			}
		}
	}

	if (closest && !vehicle) {
		// Whoever else is in the middle of the view stands farther off: keep to what is around the closest part.
		float focus[3]{};
		int count = 0;
		for (const float *center : parts) {
			const float apart[3] = { center[0] - closest[0], center[1] - closest[1], center[2] - closest[2] };
			if (Dot(apart, apart) < 1.5f * 1.5f) {
				for (int k = 0; k < 3; k++)
					focus[k] += center[k];
				count++;
			}
		}
		for (int k = 0; k < 3; k++)
			focus[k] /= (float)count;
		const float since = (float)(now - focusTime_);
		if (onFoot_ && since > 0.001f && since < 0.25f) {
			float speed = 0.0f;
			for (int k = 0; k < 3; k++)
				speed += (focus[k] - rollFocus_[k]) * view_[k * 3];
			speed /= since;
			// Faster than anyone runs is someone else taking the player's place, or a respawn.
			if (std::fabs(speed) < 15.0f)
				strafe_ += (speed - strafe_) * (1.0f - expf(-since * 8.0f));
		} else {
			strafe_ = 0.0f;
		}
		memcpy(rollFocus_, focus, sizeof(rollFocus_));
		focusTime_ = now;
		onFoot_ = true;
	} else if (vehicle || now - focusTime_ > 0.25) {
		// The player goes unseen for a frame now and then: that alone does not level the view.
		onFoot_ = false;
		strafe_ = 0.0f;
	}

	const float share = std::max(0.0f, std::min((std::fabs(strafe_) - ROLL_FROM_SPEED) / (ROLL_FULL_SPEED - ROLL_FROM_SPEED), 1.0f));
	const float target = (strafe_ < 0.0f ? -share : share) * ROLL_DEGREES * 3.14159265f / 180.0f;
	bank_ += (target - bank_) * (1.0f - expf(-dt * 5.0f));
}

bool RemasterGLES::ApplyRoll(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	// Too little to see is not worth a copy of the picture.
	if ((std::fabs(bank_) < 0.0005f && std::fabs(shakeX_) + std::fabs(shakeY_) < 0.05f) || failed_ || !vfb || !vfb->fbo)
		return false;
	if (!roll_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}
	int w, h;
	float scale;
	if (!PrepareCopy(draw, vfb, &w, &h, &scale))
		return false;
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_color");

	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);
	RollUB ub{};
	ub.region[0] = regionW / w; ub.region[1] = regionH / h;
	ub.turn[0] = cosf(bank_);
	ub.turn[1] = sinf(bank_);
	// The shake needs a margin of its own, so as never to show past the picture's edge.
	ub.turn[2] = 1.0f / (ub.turn[0] + std::fabs(ub.turn[1]) * vfb->width / std::max(1.0f, (float)vfb->height) + (driving_ ? HANDHELD_MARGIN * moving_ : 0.0f));
	ub.size[2] = shakeX_;
	ub.size[3] = shakeY_;
	ub.size[0] = vfb->width; ub.size[1] = vfb->height;

	static const float triangle[] = {
		-1.0f, -1.0f, 0.0f, 0.0f,
		 3.0f, -1.0f, 2.0f, 0.0f,
		-1.0f,  3.0f, 0.0f, 2.0f,
	};
	draw->BindFramebufferAsRenderTarget(vfb->fbo, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, "remaster_roll");
	draw->SetViewport({ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f });
	draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
	draw->BindPipeline(roll_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::COLOR_BIT, 0);
	draw->BindSamplerStates(0, 1, &linear_);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->DrawUP(triangle, 3);

	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster roll");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}

// Called as a frame is about to be shown. Returns the picture to show in its place while one scene
// wipes away into the next, or null. The game's own buffers are left as they are.
Draw::Framebuffer *RemasterGLES::Transition(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	if (!g_Config.bRemaster || generic_ || maps_.empty() || failed_)
		return nullptr;
	VirtualFramebuffer *vfb = fbman->GetDisplayVFB();
	if (!vfb || !vfb->fbo || vfb->width < 400)
		return nullptr;
	int w, h;
	draw->GetFramebufferDimensions(vfb->fbo, &w, &h);
	const double now = time_now_d();

	// The same buffer again is the same game frame again.
	if (vfb->fb_address != shownAddress_) {
		// The score bar is there for as long as one is playing. Under the darkening it is the scoreboard's.
		const bool playing = hudDrawn_ && !shadeDrawn_;
		if (playing && LevelInView() && ActiveMapIs("gr"))
			groundUntil_ = now + SPACE_SECONDS;
		if (playing && LevelInView() && ActiveMapIs("sp"))
			spaceUntil_ = now + SPACE_SECONDS;
		// Back on the ground, an interior is one of the ground's.
		if (playing && LevelInView() && ActiveMapIs("gr"))
			spaceUntil_ = 0.0;
		// Only four things wipe: reaching the screen where one picks the area to start in, coming back to
		// life, which is the first time one plays again after that screen or the scoreboard, and flying from
		// the ground up into space, and boarding a ship from space. Right after the scoreboard that screen is part of coming back to life.
		const bool arrived = areaDrawn_ && now - areaTime_ > 1.0 && now - boardTime_ > 5.0;
		const bool respawned = playing && wasMenu_;
		const bool toSpace = ActiveMapIs("sp") && now < groundUntil_;
		// Not again for a while, as the ship's mouth can show space and inside by turns.
		const bool boarded = playing && LevelInView() && ActiveMapIs("in") && now < spaceUntil_ && now - boardedTime_ > BOARD_AGAIN_SECONDS;
		if (boarded) {
			boardedTime_ = now;
			spaceUntil_ = 0.0;
		}
		const bool changed = arrived || respawned || toSpace || boarded;
		if (changed) {
			wasMenu_ = false;
			groundUntil_ = 0.0;
		}
		if (menuDrawn_ || areaDrawn_) {
			wasMenu_ = true;
			groundUntil_ = 0.0;
			spaceUntil_ = 0.0;
		}
		if (menuDrawn_)
			boardTime_ = now;
		if (areaDrawn_)
			areaTime_ = now;
		areaDrawn_ = false;
		if (changed && shownAddress_ != 0 && wipeAt_ >= 1.0f) {
			// The buffer shown until now still holds the old scene.
			VirtualFramebuffer *old = nullptr;
			for (VirtualFramebuffer *other : fbman->Framebuffers()) {
				if (other->fb_address == shownAddress_ && other->fbo && other->renderWidth == vfb->renderWidth && other->renderHeight == vfb->renderHeight)
					old = other;
			}
			int oldW = 0, oldH = 0;
			if (old)
				draw->GetFramebufferDimensions(old->fbo, &oldW, &oldH);
			if (old && oldW == w && oldH == h && PrepareWipe(draw, w, h)) {
				draw->BlitFramebuffer(old->fbo, 0, 0, w, h, held_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_hold");
				const uint32_t random = (uint32_t)(int64_t)(now * 1000000.0) * 2654435761u;
				wipeStyle_ = (random >> 8) % 4;  // Sideways or vertical, diagonal, clock, circle.
				wipeWay_ = (random >> 16) % 4;
				wipeAt_ = 0.0f;
				wipeTime_ = now;
			}
		}
		shownAddress_ = vfb->fb_address;
		menuDrawn_ = false;
		hudDrawn_ = false;
		shadeDrawn_ = false;
	}

	if (wipeAt_ >= 1.0f)
		return nullptr;
	// The frames around a load take long. Do not let one of them swallow the wipe.
	wipeAt_ += (float)std::max(0.0, std::min(now - wipeTime_, 1.0 / 30.0)) / WIPE_SECONDS;
	wipeTime_ = now;
	// Whatever is pressed during the wipe would act on a screen that cannot be seen yet.
	__CtrlHoldGameInput(0.1);
	if (wipeAt_ >= 1.0f || !PrepareWipe(draw, w, h))
		return nullptr;

	const float scale = (float)vfb->renderWidth / (float)vfb->bufferWidth;
	WipeUB ub{};
	ub.region[0] = std::min((float)w, vfb->width * scale) / w;
	ub.region[1] = std::min((float)h, vfb->height * scale) / h;
	static const float straight[4][2] = { { 1.0f, 0.0f }, { -1.0f, 0.0f }, { 0.0f, 1.0f }, { 0.0f, -1.0f } };
	static const float across[4][2] = { { 1.0f, 1.0f }, { -1.0f, 1.0f }, { 1.0f, -1.0f }, { -1.0f, -1.0f } };
	ub.how[0] = wipeAt_;
	ub.how[1] = wipeStyle_ < 2 ? 0.0f : (float)(wipeStyle_ - 1);
	if (wipeStyle_ < 2) {
		const float *way = wipeStyle_ == 0 ? straight[wipeWay_] : across[wipeWay_];
		ub.how[2] = way[0];
		ub.how[3] = way[1];
	} else {
		ub.how[2] = (wipeWay_ & 1) ? -1.0f : 1.0f;
	}
	ub.edge[0] = WIPE_SOFTNESS;

	static const float triangle[] = {
		-1.0f, -1.0f, 0.0f, 0.0f,
		 3.0f, -1.0f, 2.0f, 0.0f,
		-1.0f,  3.0f, 0.0f, 2.0f,
	};
	draw->BindFramebufferAsRenderTarget(out_, { RPAction::CLEAR, RPAction::DONT_CARE, RPAction::DONT_CARE }, "remaster_wipe");
	draw->SetViewport({ 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f });
	draw->SetScissorRect(0, 0, w, h);
	draw->BindPipeline(wipe_);
	draw->BindFramebufferAsTexture(held_, 0, Aspect::COLOR_BIT, 0);
	draw->BindFramebufferAsTexture(vfb->fbo, 1, Aspect::COLOR_BIT, 0);
	SamplerState *samplers[2] = { nearest_, nearest_ };
	draw->BindSamplerStates(0, 2, samplers);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->DrawUP(triangle, 3);

	draw->BindTexture(0, nullptr);
	draw->BindTexture(1, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return out_;
}

// Color buffers for the old picture and for the mix.
bool RemasterGLES::PrepareWipe(Draw::DrawContext *draw, int w, int h) {
	if (!wipe_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}
	if (w != wipeWidth_ || h != wipeHeight_ || !held_ || !out_) {
		if (held_) held_->Release();
		if (out_) out_->Release();
		held_ = draw->CreateFramebuffer({ w, h, 1, 1, 0, false, "remaster_held" });
		out_ = draw->CreateFramebuffer({ w, h, 1, 1, 0, false, "remaster_wiped" });
		wipeWidth_ = w;
		wipeHeight_ = h;
		// Any wipe under way lost its old picture.
		wipeAt_ = 1.0f;
	}
	return held_ && out_;
}

bool RemasterGLES::PrepareCopy(Draw::DrawContext *draw, VirtualFramebuffer *vfb, int *w, int *h, float *scale) {
	draw->GetFramebufferDimensions(vfb->fbo, w, h);
	if (*w != width_ || *h != height_) {
		if (copy_) copy_->Release();
		copy_ = draw->CreateFramebuffer({ *w, *h, 1, 1, 0, true, "remaster_copy" });
		width_ = *w;
		height_ = *h;
	}
	*scale = (float)vfb->renderWidth / (float)vfb->bufferWidth;
	return copy_ != nullptr;
}

// Remembers the camera and the sun, and picks the draws that cast shadows.
void RemasterGLES::OnGenericDraw(bool identityView) {
	if (gstate.projMatrix[11] == 0.0f)
		return;
	if (!identityView) {
		sceneDraws_++;
		float temp[12];
		memcpy(view_, GetRenderViewMatrix(temp), sizeof(view_));
		memcpy(proj_, gstate.projMatrix, sizeof(proj_));
		zCenter_ = getFloat24(gstate.viewportzcenter);
		zScale_ = getFloat24(gstate.viewportzscale);
		RememberViewport();
	}
	// White is what some see-through effects set.
	if (gstate.isFogEnabled() && gstate.isDepthWriteEnabled() && (gstate.fogcolor & 0xFFFFFF) != 0xFFFFFF)
		fogSeen_ = gstate.fogcolor & 0xFFFFFF;
	// The sun may come with either kind of view: some games put the camera into the world matrix.
	if (gstate.isLightingEnabled()) {
		for (int i = 0; i < 4; i++) {
			const u32 color = gstate.getDiffuseColor(i);
			const int weight = (color & 0xFF) + ((color >> 8) & 0xFF) + ((color >> 16) & 0xFF);
			if (!gstate.isLightChanEnabled(i) || gstate.getLightType(i) != GE_LIGHTTYPE_DIRECTIONAL || weight <= gameSunWeight_)
				continue;
			float dir[3];
			for (int k = 0; k < 3; k++)
				dir[k] = getFloat24(gstate.lpos[i * 3 + k]);
			if (Dot(dir, dir) < 0.0001f)
				continue;
			Normalize(dir);
			memcpy(gameSun_, dir, sizeof(gameSun_));
			gameSunWeight_ = weight;
			// With an identity view, the game lights in camera space.
			gameSunInCamera_ = identityView;
			haveGameSun_ = true;
		}
	}
	// Solid things, and cut-outs like leaves. The sky and see-through effects do not write depth or blend.
	liveCaster_ = gstate.isDepthTestEnabled() && gstate.isDepthWriteEnabled() &&
		(!gstate.isAlphaBlendEnabled() || gstate.isAlphaTestEnabled());
}

// Each draw may have its own view translation, so the common space is the camera's.
void RemasterGLES::AddLiveCaster(GEPrimitiveType prim, const u8 *positions, const u8 *uvs, int stride, const u16 *indices, int count, GLRTexture *texture) {
	if ((prim != GE_PRIM_TRIANGLES && prim != GE_PRIM_TRIANGLE_STRIP) || count < 3)
		return;
	const bool strip = prim == GE_PRIM_TRIANGLE_STRIP;
	const float *w = gstate.worldMatrix;
	float temp[12];
	const float *v = GetRenderViewMatrix(temp);
	// How far that has moved the camera back, along its line of sight.
	const float back = gstate.projMatrix[11] < 0.0f ? gstate_c.cameraPullback : -gstate_c.cameraPullback;
	// Some games leave the alpha test on for everything. Only textures with holes in them need it here.
	const float alphaRef = texture && uvs && !gstate_c.textureSolidAlpha ? std::max(0.1f, gstate.getAlphaTestRef() / 255.0f) : 0.0f;
	if (!alphaRef)
		texture = nullptr;
	const size_t start = casters_.size() / 5;
	bool moves = false;
	if (casters_.size() >= MAX_LIVE_FLOATS)
		return;
	int lower, upper;
	VertexRange(indices, count, &lower, &upper);
	scratch_.resize((size_t)(upper - lower + 1) * 5);
	// View times world, once per draw rather than both for every vertex.
	float m[12];
	for (int column = 0; column < 4; column++) {
		for (int k = 0; k < 3; k++)
			m[column * 3 + k] = v[k] * w[column * 3] + v[3 + k] * w[column * 3 + 1] + v[6 + k] * w[column * 3 + 2] + (column == 3 ? v[9 + k] : 0.0f);
	}
	for (int i = lower; i <= upper; i++) {
		float p[3];
		memcpy(p, positions + (size_t)i * stride, 12);
		float *out = &scratch_[(size_t)(i - lower) * 5];
		for (int k = 0; k < 3; k++)
			out[k] = m[k] * p[0] + m[3 + k] * p[1] + m[6 + k] * p[2] + m[9 + k];
		if (texture)
			memcpy(out + 3, uvs + (size_t)i * stride, 8);
		else
			out[3] = out[4] = 0.0f;
	}
	if (driving_) {
		// The first vertex, known again next frame by where the model has it.
		u32 bits[3];
		memcpy(bits, positions + (size_t)lower * stride, 12);
		const uint64_t key = ((uint64_t)bits[0] * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)bits[1] << 21) ^ bits[2] ^ ((uint64_t)count << 40);
		Seen seen;
		memcpy(seen.p, scratch_.data(), sizeof(seen.p));
		// The camera falling back is not the car driving.
		seen.p[2] += back;
		seenNow_.push_back({ key, seen });
		moves = std::binary_search(movers_.begin(), movers_.end(), key);
		// What is small and sits right in front of the camera is the car being driven.
		float low[3], high[3];
		memcpy(low, scratch_.data(), sizeof(low));
		memcpy(high, scratch_.data(), sizeof(high));
		for (size_t i = 0; i + 5 <= scratch_.size(); i += 5) {
			for (int k = 0; k < 3; k++) {
				low[k] = std::min(low[k], scratch_[i + k]);
				high[k] = std::max(high[k], scratch_[i + k]);
			}
		}
		if (low[0] > -1.8f && high[0] < 1.8f && high[2] + back < -1.5f && low[2] + back > -11.0f && low[1] > -4.0f && high[1] < 1.0f && high[1] - low[1] > 0.15f) {
			for (int k = 0; k < 3; k++) {
				carLowNow_[k] = std::min(carLowNow_[k], low[k]);
				carHighNow_[k] = std::max(carHighNow_[k], high[k]);
			}
		}
	}
	const float reach = LIVE_FAR_AREA * reach_;
	for (int first = 0; first + 3 <= count && casters_.size() < MAX_LIVE_FLOATS; first += strip ? 1 : 3) {
		const float *corners[3];
		for (int corner = 0; corner < 3; corner++)
			corners[corner] = &scratch_[(size_t)((indices ? indices[first + corner] : first + corner) - lower) * 5];
		// Strips are joined up with empty triangles.
		if (corners[0] == corners[1] || corners[1] == corners[2] || corners[0] == corners[2])
			continue;
		bool nearby = false, huge = false;
		for (int corner = 0; corner < 3; corner++) {
			const float *a = corners[corner], *b = corners[(corner + 1) % 3];
			// Within reach of the box in front of the camera, and some way around it for what shades into it.
			nearby = nearby || (std::fabs(a[0]) < reach && std::fabs(a[1]) < reach && a[2] < reach * 0.25f && a[2] > -reach * 1.25f);
			const float edge[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
			huge = huge || Dot(edge, edge) > LIVE_AREA * LIVE_AREA * 0.25f;
		}
		if (!nearby || huge)
			continue;
		const size_t at = casters_.size();
		casters_.resize(at + 15);
		for (int corner = 0; corner < 3; corner++)
			memcpy(&casters_[at + corner * 5], corners[corner], 5 * sizeof(float));
	}
	if (casters_.size() / 5 == start)
		return;
	if (casterBatches_.empty() || casterBatches_.back().texture != texture || casterBatches_.back().alphaRef != alphaRef || casterBatches_.back().moves != moves)
		casterBatches_.push_back({ start, texture, alphaRef, moves });
}

// Follows the camera from how what stands still seems to move, as some games move their origin around.
// Also reads the weather off the fog, which is grey under an overcast sky.
void RemasterGLES::UpdateDriving() {
	const double now = CoreTiming::GetGlobalTimeUs() * 0.000001;
	const float dt = (float)std::max(0.0, std::min(now - driveTime_, 0.1));
	driveTime_ = now;

	// Where things seen in both frames put the camera. Most of them stand still, so the middle value holds.
	std::vector<float> *moves = moves_;
	for (int i = 0; i < 3; i++)
		moves[i].clear();
	const auto byKey = [](const std::pair<uint64_t, Seen> &a, const std::pair<uint64_t, Seen> &b) {
		return a.first < b.first;
	};
	std::sort(seenNow_.begin(), seenNow_.end(), byKey);
	for (const auto &seen : seenNow_) {
		const auto before = std::lower_bound(seenBefore_.begin(), seenBefore_.end(), seen, byKey);
		if (before == seenBefore_.end() || before->first != seen.first)
			continue;
		for (int i = 0; i < 3; i++)
			moves[i].push_back(Dot(&viewBefore_[i * 3], before->second.p) - Dot(&view_[i * 3], seen.second.p));
	}
	float move[3]{};
	const bool enough = moves[0].size() >= 6;
	if (enough) {
		for (int i = 0; i < 3; i++) {
			std::nth_element(moves[i].begin(), moves[i].begin() + moves[i].size() / 2, moves[i].end());
			move[i] = moves[i][moves[i].size() / 2];
		}
	}
	const bool plausible = Dot(move, move) < 8.0f * 8.0f;
	// The camera jumped, or nothing is as it was: what was kept is of another place.
	if (!enough || !plausible)
		farValid_ = false;
	// What goes some other way than the rest is moving by itself. Models drawn more than once cannot be told
	// apart, and count as still.
	moversNow_.clear();
	if (enough && plausible) {
		for (size_t i = 0; i < seenNow_.size(); i++) {
			const auto &seen = seenNow_[i];
			if ((i > 0 && seenNow_[i - 1].first == seen.first) || (i + 1 < seenNow_.size() && seenNow_[i + 1].first == seen.first))
				continue;
			const auto before = std::lower_bound(seenBefore_.begin(), seenBefore_.end(), seen, byKey);
			if (before == seenBefore_.end() || before->first != seen.first || (before + 1 != seenBefore_.end() && (before + 1)->first == seen.first))
				continue;
			float off = 0.0f;
			for (int k = 0; k < 3; k++) {
				const float d = Dot(&viewBefore_[k * 3], before->second.p) - Dot(&view_[k * 3], seen.second.p) - move[k];
				off += d * d;
			}
			if (off > 0.15f * 0.15f)
				moversNow_.push_back(seen.first);
		}
	}
	// Something that just set off may be standing in the kept map.
	if (!std::includes(movers_.begin(), movers_.end(), moversNow_.begin(), moversNow_.end()))
		farValid_ = false;
	movers_.swap(moversNow_);
	float speed = 0.0f, turn = 0.0f;
	if (dt > 0.001f && plausible) {
		for (int i = 0; i < 3; i++)
			travel_[i] += move[i];
		speed = sqrtf(Dot(move, move)) / dt;
		// The turn: how far the old line of sight has swung to the side.
		float ahead[3];
		for (int i = 0; i < 3; i++)
			ahead[i] = viewBefore_[i * 3 + 2];
		const float side = view_[0] * ahead[0] + view_[3] * ahead[1] + view_[6] * ahead[2];
		if (std::fabs(side) < 0.2f)
			turn = side / dt;
	}
	if (dt > 0.0f) {
		const float follow = 1.0f - expf(-dt * 4.0f);
		speed_ += (speed - speed_) * follow;
		turn_ += (turn - turn_) * follow;
	}
	memcpy(viewBefore_, view_, sizeof(viewBefore_));
	seenBefore_.swap(seenNow_);
	seenNow_.clear();

	const float r = (fogSeen_ & 0xFF) / 255.0f, g = ((fogSeen_ >> 8) & 0xFF) / 255.0f, b = ((fogSeen_ >> 16) & 0xFF) / 255.0f;
	const float most = std::max({ r, g, b }), least = std::min({ r, g, b });
	const bool overcast = fogSeen_ != 0 && most > 0.3f && most < 0.82f && most - least < 0.12f * most;
	if (wet_ < 0.0f)
		wet_ = overcast ? 1.0f : 0.0f;
	else
		wet_ = std::max(0.0f, std::min(wet_ + (overcast ? dt : -dt) * 0.5f, 1.0f));
}

bool RemasterGLES::ApplyGrass(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (failed_ || !grass_ || !vfb || !vfb->fbo || zScale_ == 0.0f || proj_[0] == 0.0f || proj_[11] == 0.0f || vpXScale_ == 0.0f || vpYScale_ == 0.0f)
		return false;
	// The road is found from the car.
	if (carLow_[0] > carHigh_[0])
		return false;
	int w, h;
	float scale;
	if (!PrepareCopy(draw, vfb, &w, &h, &scale))
		return false;
	constexpr int VERTICES = GRASS_TUFTS * 6;
	if (!grassBuffer_) {
		std::vector<float> blades;
		blades.reserve((size_t)VERTICES * 5);
		u32 seed = 3;
		auto next = [&seed]() {
			seed = seed * 1664525u + 1013904223u;
			return (float)(seed >> 8) / 16777216.0f;
		};
		for (int i = 0; i < GRASS_TUFTS; i++) {
			const float x = next(), y = next(), own = next();
			for (int blade = 0; blade < 2; blade++) {
				const float corners[3][2] = { { -1.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } };
				for (const auto &c : corners) {
					const float vertex[5] = { x, y, own, c[0] + 4.0f * blade, c[1] };
					blades.insert(blades.end(), vertex, vertex + 5);
				}
			}
		}
		grassBuffer_ = draw->CreateBuffer(blades.size() * sizeof(float), BufferUsageFlag::VERTEXDATA);
		draw->UpdateBuffer(grassBuffer_, (const uint8_t *)blades.data(), 0, blades.size() * sizeof(float), UPDATE_DISCARD);
	}
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_color");
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::DEPTH_BIT, FB_BLIT_NEAREST, "remaster_depth");
	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);

	int axis = 0;
	for (int k = 1; k < 3; k++) {
		if (std::fabs(view_[k * 3 + 1]) > std::fabs(view_[axis * 3 + 1]))
			axis = k;
	}
	const int east = (axis + 1) % 3, north = (axis + 2) % 3;
	const float sign = view_[axis * 3 + 1] < 0.0f ? -1.0f : 1.0f;

	GrassUB ub{};
	ub.zrow[0] = proj_[10]; ub.zrow[1] = proj_[14]; ub.zrow[2] = proj_[11]; ub.zrow[3] = proj_[15];
	ub.vpz[0] = zCenter_; ub.vpz[1] = zScale_;
	ub.proj[0] = proj_[0]; ub.proj[1] = proj_[5]; ub.proj[2] = proj_[8]; ub.proj[3] = proj_[9];
	ub.screen[0] = vfb->width / vpXScale_; ub.screen[1] = (offsetX_ - vpXCenter_) / vpXScale_;
	ub.screen[2] = vfb->height / vpYScale_; ub.screen[3] = (offsetY_ - vpYCenter_) / vpYScale_;
	ub.region[0] = regionW / w; ub.region[1] = regionH / h;
	for (int i = 0; i < 3; i++) {
		ub.up[i] = sign * view_[axis * 3 + i];
		ub.east[i] = view_[east * 3 + i];
		ub.north[i] = view_[north * 3 + i];
	}
	ub.up[3] = ub.up[0] * (carLow_[0] + carHigh_[0]) * 0.5f + ub.up[1] * carLow_[1] + ub.up[2] * (carLow_[2] + carHigh_[2]) * 0.5f;
	ub.at[0] = (float)fmod(travel_[east], (double)GRASS_BOX);
	ub.at[1] = (float)fmod(travel_[north], (double)GRASS_BOX);
	ub.at[2] = -view_[east * 3 + 2] * GRASS_BOX * 0.4f;
	ub.at[3] = -view_[north * 3 + 2] * GRASS_BOX * 0.4f;

	draw->BindFramebufferAsRenderTarget(vfb->fbo, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, "remaster_grass");
	draw->SetViewport({ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f });
	draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
	draw->BindPipeline(grass_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
	draw->BindFramebufferAsTexture(copy_, 1, Aspect::COLOR_BIT, 0);
	draw->BindSamplerStates(0, 1, &nearest_);
	draw->BindSamplerStates(1, 1, &nearest_);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->BindVertexBuffer(grassBuffer_, 0);
	draw->Draw(VERTICES, 0);

	draw->BindTexture(1, nullptr);
	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster grass");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}

// Wet ground first, then the drops in the air and their splashes.
bool RemasterGLES::ApplyRain(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (wet_ <= 0.0f || failed_ || !vfb || !vfb->fbo || zScale_ == 0.0f || proj_[0] == 0.0f || proj_[11] == 0.0f || vpXScale_ == 0.0f || vpYScale_ == 0.0f)
		return false;
	if (!caster_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}
	int w, h;
	float scale;
	if (!weather_ || !splash_ || !dust_ || !PrepareCopy(draw, vfb, &w, &h, &scale))
		return false;
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_color");
	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::DEPTH_BIT, FB_BLIT_NEAREST, "remaster_depth");
	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);
	const double time = fmod(time_now_d(), 600.0);

	int axis = 0;
	for (int k = 1; k < 3; k++) {
		if (std::fabs(view_[k * 3 + 1]) > std::fabs(view_[axis * 3 + 1]))
			axis = k;
	}
	const int east = (axis + 1) % 3, north = (axis + 2) % 3;
	const float sign = view_[axis * 3 + 1] < 0.0f ? -1.0f : 1.0f;

	WeatherUB ub{};
	ub.zrow[0] = proj_[10]; ub.zrow[1] = proj_[14]; ub.zrow[2] = proj_[11]; ub.zrow[3] = proj_[15];
	ub.vpz[0] = zCenter_; ub.vpz[1] = zScale_; ub.vpz[2] = wet_; ub.vpz[3] = (float)time;
	ub.proj[0] = proj_[0]; ub.proj[1] = proj_[5]; ub.proj[2] = proj_[8]; ub.proj[3] = proj_[9];
	ub.screen[0] = vfb->width / vpXScale_; ub.screen[1] = (offsetX_ - vpXCenter_) / vpXScale_;
	ub.screen[2] = vfb->height / vpYScale_; ub.screen[3] = (offsetY_ - vpYCenter_) / vpYScale_;
	ub.region[0] = regionW / w; ub.region[1] = regionH / h;
	for (int i = 0; i < 3; i++) {
		ub.up[i] = sign * view_[axis * 3 + i];
		ub.east[i] = view_[east * 3 + i];
		ub.north[i] = view_[north * 3 + i];
		ub.low[i] = carLow_[i];
		ub.high[i] = carHigh_[i];
	}
	// Wrapped, to keep the pattern sharp after a long drive.
	ub.at[0] = (float)fmod(travel_[east], 2000.0);
	ub.at[1] = (float)fmod(travel_[north], 2000.0);
	ub.sky[0] = (fogSeen_ & 0xFF) / 255.0f; ub.sky[1] = ((fogSeen_ >> 8) & 0xFF) / 255.0f; ub.sky[2] = ((fogSeen_ >> 16) & 0xFF) / 255.0f;

	static const float triangle[] = {
		-1.0f, -1.0f, 0.0f, 0.0f,
		 3.0f, -1.0f, 2.0f, 0.0f,
		-1.0f,  3.0f, 0.0f, 2.0f,
	};
	draw->BindFramebufferAsRenderTarget(vfb->fbo, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, "remaster_weather");
	draw->SetViewport({ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f });
	draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
	draw->BindPipeline(weather_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
	draw->BindFramebufferAsTexture(copy_, 1, Aspect::COLOR_BIT, 0);
	draw->BindSamplerStates(0, 1, &nearest_);
	draw->BindSamplerStates(1, 1, &linear_);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->DrawUP(triangle, 3);

	// Splashes: each lives a moment at one spot of the road or of the car, so that the road's pass by.
	static const float corners[6][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 } };
	std::vector<float> &quads = rainQuads_;
	quads.clear();
	// The height of the road, from the underside of the car.
	const bool haveCar = carLow_[0] <= carHigh_[0];
	float road = -2.0f;
	if (haveCar)
		road = ub.up[0] * (carLow_[0] + carHigh_[0]) * 0.5f + ub.up[1] * carLow_[1] + ub.up[2] * (carLow_[2] + carHigh_[2]) * 0.5f;
	// Ahead of the camera, along the ground. The camera looks along -Z.
	const float aheadEast = -view_[east * 3 + 2] * SPLASH_BOX * 0.4f;
	const float aheadNorth = -view_[north * 3 + 2] * SPLASH_BOX * 0.4f;
	auto wrap = [](double from) {
		return (float)(from - SPLASH_BOX * floor(from / SPLASH_BOX + 0.5));
	};
	for (int i = 0; i < SPLASH_COUNT + CAR_SPLASH_COUNT; i++) {
		const bool onCar = i >= SPLASH_COUNT;
		if (onCar && !haveCar)
			break;
		const double life = time / SPLASH_SECONDS + i * 0.618034;
		u32 seed = (u32)i * 2654435761u + (u32)life * 1013904223u;
		seed = (seed ^ (seed >> 15)) * 2246822519u;
		seed ^= seed >> 13;
		const float rx = (seed & 0xFFFF) / 65535.0f;
		const float rz = ((seed >> 16) & 0xFFFF) / 65535.0f;
		float spot[3];
		if (onCar) {
			// Over the top of the car, a little in from its sides.
			spot[0] = carLow_[0] + (carHigh_[0] - carLow_[0]) * (0.1f + 0.8f * rx);
			spot[1] = carHigh_[1] - (carHigh_[1] - carLow_[1]) * 0.15f;
			spot[2] = carLow_[2] + (carHigh_[2] - carLow_[2]) * (0.1f + 0.8f * rz);
		} else {
			const float atEast = wrap(rx * SPLASH_BOX - travel_[east] - aheadEast) + aheadEast;
			const float atNorth = wrap(rz * SPLASH_BOX - travel_[north] - aheadNorth) + aheadNorth;
			for (int k = 0; k < 3; k++)
				spot[k] = ub.east[k] * atEast + ub.north[k] * atNorth + ub.up[k] * road;
		}
		const float wClip = proj_[11] * spot[2];
		if (wClip < 1.0f)
			continue;
		const float x = ((proj_[0] * spot[0] + proj_[8] * spot[2]) / wClip * vpXScale_ + vpXCenter_ - offsetX_) / vfb->width;
		const float y = ((proj_[5] * spot[1] + proj_[9] * spot[2]) / wClip * vpYScale_ + vpYCenter_ - offsetY_) / vfb->height;
		if (x < 0.0f || x > 1.0f || y < 0.0f || y > 1.0f)
			continue;
		const float shape = (float)((seed >> 7) % 16);
		const float age = floorf((float)(life - floor(life)) * 64.0f);
		for (const auto &c : corners) {
			const float vertex[5] = { x, y, -spot[2], c[0] + 4.0f * shape, c[1] + 4.0f * age };
			quads.insert(quads.end(), vertex, vertex + 5);
		}
	}
	// Rain takes its color from the game's own grey sky.
	float tint[3];
	for (int k = 0; k < 3; k++)
		tint[k] = ((fogSeen_ >> (k * 8)) & 0xFF) / 255.0f * 0.5f + 0.5f;
	SplashUB splash{};
	memcpy(splash.zrow, ub.zrow, sizeof(splash.zrow));
	memcpy(splash.vpz, ub.vpz, sizeof(splash.vpz));
	memcpy(splash.region, ub.region, sizeof(splash.region));
	memcpy(splash.color, tint, sizeof(tint));
	splash.color[3] = 0.7f * wet_;
	draw->BindPipeline(splash_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
	draw->BindSamplerStates(0, 1, &nearest_);
	draw->UpdateDynamicUniformBuffer(&splash, sizeof(splash));
	if (!quads.empty())
		draw->DrawUP(quads.data(), (int)(quads.size() / 5));

	// Falling drops, in a box that travels with the camera. Each streak runs the way it moves as seen from
	// the camera, so they slant with speed.
	quads.clear();
	float camera[3];
	for (int k = 0; k < 3; k++)
		camera[k] = (float)fmod(travel_[k], (double)RAIN_BOX * 100.0);
	const float forward[3] = { view_[2], view_[5], view_[8] };
	float fall[3]{};
	fall[axis] = -sign * RAIN_SPEED;
	u32 seed = 7;
	auto next = [&seed]() {
		seed = seed * 1664525u + 1013904223u;
		return (float)(seed >> 8) / 16777216.0f;
	};
	for (int i = 0; i < RAIN_COUNT; i++) {
		float offset[3], head[3], tail[3];
		const float pace = 0.8f + 0.4f * next();
		for (int k = 0; k < 3; k++) {
			const double from = next() * RAIN_BOX + time * fall[k] * pace - camera[k];
			offset[k] = (float)(from - RAIN_BOX * floor(from / RAIN_BOX + 0.5));
		}
		for (int k = 0; k < 3; k++)
			head[k] = view_[k] * offset[0] + view_[3 + k] * offset[1] + view_[6 + k] * offset[2];
		float moving[3];
		for (int k = 0; k < 3; k++)
			moving[k] = fall[k] * pace + forward[k] * speed_ * 0.5f;
		for (int k = 0; k < 3; k++)
			tail[k] = head[k] - (view_[k] * moving[0] + view_[3 + k] * moving[1] + view_[6 + k] * moving[2]) * RAIN_STREAK;
		const float w0 = proj_[11] * head[2], w1 = proj_[11] * tail[2];
		if (w0 < 1.0f || w1 < 1.0f || -head[2] >= RAIN_BOX * 0.5f)
			continue;
		const float ax = (proj_[0] * head[0] + proj_[8] * head[2]) / w0 * vpXScale_ + vpXCenter_ - offsetX_;
		const float ay = (proj_[5] * head[1] + proj_[9] * head[2]) / w0 * vpYScale_ + vpYCenter_ - offsetY_;
		const float bx = (proj_[0] * tail[0] + proj_[8] * tail[2]) / w1 * vpXScale_ + vpXCenter_ - offsetX_;
		const float by = (proj_[5] * tail[1] + proj_[9] * tail[2]) / w1 * vpYScale_ + vpYCenter_ - offsetY_;
		float dx = bx - ax, dy = by - ay;
		const float length = sqrtf(dx * dx + dy * dy);
		if (length < 0.5f || length > 130.0f || std::min(ax, bx) > vfb->width || std::max(ax, bx) < 0.0f || std::min(ay, by) > vfb->height || std::max(ay, by) < 0.0f)
			continue;
		dx /= length;
		dy /= length;
		// Nearer drops are thicker.
		const float half = std::max(0.9f, std::min(14.0f / -head[2], 1.8f));
		for (const auto &c : corners) {
			const float along = (c[1] + 1.0f) * 0.5f;
			const float sx = ax + (bx - ax) * along - dy * c[0] * half;
			const float sy = ay + (by - ay) * along + dx * c[0] * half;
			const float vertex[5] = { sx / vfb->width * 2.0f - 1.0f, sy / vfb->height * 2.0f - 1.0f, head[2], c[0], c[1] * 0.7f };
			quads.insert(quads.end(), vertex, vertex + 5);
		}
	}
	if (!quads.empty()) {
		DustUB drops{};
		memcpy(drops.zrow, ub.zrow, sizeof(drops.zrow));
		memcpy(drops.vpz, ub.vpz, sizeof(drops.vpz));
		memcpy(drops.region, ub.region, sizeof(drops.region));
		memcpy(drops.color, tint, sizeof(tint));
		drops.color[3] = 2.0f;
		drops.range[0] = RAIN_BOX * 0.35f; drops.range[1] = RAIN_BOX * 0.5f;
		drops.range[2] = 0.45f * wet_; drops.range[3] = 0.6f * wet_;
		draw->BindPipeline(dust_);
		draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
		draw->BindFramebufferAsTexture(copy_, 1, Aspect::COLOR_BIT, 0);
		draw->BindSamplerStates(0, 1, &nearest_);
		draw->BindSamplerStates(1, 1, &nearest_);
		draw->UpdateDynamicUniformBuffer(&drops, sizeof(drops));
		draw->DrawUP(quads.data(), (int)(quads.size() / 5));
	}

	draw->BindTexture(1, nullptr);
	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster rain");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}

// A camera held by hand, while driving: it leans into turns, trembles and falls back as the car speeds up.
// Standing still it is steady.
void RemasterGLES::UpdateHandheld() {
	const float fast = std::max(0.0f, std::min(speed_ / HANDHELD_FULL_SPEED, 1.0f));
	// Comes in gradually, and not for the little that the measure of speed may wobble.
	moving_ = std::max(0.0f, std::min((speed_ - 1.0f) / 4.0f, 1.0f));
	const double t = CoreTiming::GetGlobalTimeUs() * 0.000001;
	// Waves that do not line up, so it does not look like a pattern.
	auto wander = [t](double a, double b, double c) {
		return (float)(sin(t * a) * 0.55 + sin(t * b + 1.7) * 0.3 + sin(t * c + 4.1) * 0.15);
	};
	const float amount = moving_ * (0.6f + 1.9f * fast);
	shakeX_ = amount * wander(2.3, 5.9, 13.1);
	shakeY_ = amount * wander(2.9, 7.3, 17.0);
	const float lean = std::max(-1.0f, std::min(turn_ / HANDHELD_FULL_TURN, 1.0f)) * ROLL_DEGREES * std::min(speed_ / 8.0f, 1.0f);
	bank_ = (lean + moving_ * (0.12f + 0.4f * fast) * wander(1.9, 4.7, 11.3)) * 3.14159265f / 180.0f;
	const float pull = moving_ * CAMERA_PULL * std::min(1.0f, sqrtf(fast));
	g_cameraPullback += (pull - g_cameraPullback) * 0.08f;
	if (g_cameraPullback < 0.02f && pull == 0.0f)
		g_cameraPullback = 0.0f;
}

// Draws this frame's casters from the sun, then darkens the finished scene where the sun does not reach.
// Nothing is carried between frames, so the shadows do not lag behind moving things.
bool RemasterGLES::ApplyLiveShadows(Draw::DrawContext *draw, FramebufferManagerCommon *fbman) {
	using namespace Draw;
	// Swapped, not copied or freed, so that the memory serves again next frame.
	std::vector<float> &casters = frameCasters_;
	casters.swap(casters_);
	casters_.clear();
	std::vector<CasterBatch> &batches = frameBatches_;
	batches.swap(casterBatches_);
	casterBatches_.clear();
	gameSunWeight_ = 0;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (casters.empty() || failed_ || !vfb || !vfb->fbo || zScale_ == 0.0f || proj_[0] == 0.0f || proj_[5] == 0.0f || vpXScale_ == 0.0f || vpYScale_ == 0.0f)
		return false;
	if (!caster_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}
	if (!modelShadow_)
		modelShadow_ = draw->CreateFramebuffer({ LIVE_SHADOW_SIZE, LIVE_SHADOW_SIZE, 1, 1, 0, true, "remaster_live" });
	if (!farShadow_)
		farShadow_ = draw->CreateFramebuffer({ LIVE_FAR_SIZE, LIVE_FAR_SIZE, 1, 1, 0, true, "remaster_live_far" });
	int w, h;
	float scale;
	if (!modelShadow_ || !farShadow_ || !PrepareCopy(draw, vfb, &w, &h, &scale))
		return false;
	GLRenderManager *render = (GLRenderManager *)draw->GetNativeObject(NativeObject::RENDER_MANAGER);

	// World up in camera space: whichever world axis the camera sees as most upright.
	int axis = 0;
	for (int k = 1; k < 3; k++) {
		if (std::fabs(view_[k * 3 + 1]) > std::fabs(view_[axis * 3 + 1]))
			axis = k;
	}
	float up[3];
	for (int i = 0; i < 3; i++)
		up[i] = view_[axis * 3 + 1] < 0.0f ? -view_[axis * 3 + i] : view_[axis * 3 + i];
	Normalize(up);
	// The sun, never below the lowest elevation. Without one in the game, from behind the camera's left.
	float sun[3] = { -0.5f, 0.7f, 0.5f };
	if (!haveGameSun_ && driving_) {
		// Without one in the game, it is put where that was on first sight and stays there in the world,
		// rather than turning with the camera.
		if (!haveWorldSun_) {
			for (int i = 0; i < 3; i++)
				worldSun_[i] = Dot(&view_[i * 3], sun);
			haveWorldSun_ = true;
		}
		for (int i = 0; i < 3; i++)
			sun[i] = view_[i] * worldSun_[0] + view_[3 + i] * worldSun_[1] + view_[6 + i] * worldSun_[2];
	}
	if (haveGameSun_ && gameSunInCamera_) {
		memcpy(sun, gameSun_, sizeof(sun));
	} else if (haveGameSun_) {
		for (int i = 0; i < 3; i++)
			sun[i] = gameSun_[0] * view_[i] + gameSun_[1] * view_[3 + i] + gameSun_[2] * view_[6 + i];
	}
	Normalize(sun);
	const float height = Dot(sun, up);
	const float minElevation = LIVE_MIN_ELEVATION * 3.14159265f / 180.0f;
	if (height < sinf(minElevation)) {
		float flat[3];
		for (int i = 0; i < 3; i++)
			flat[i] = sun[i] - up[i] * height;
		Normalize(flat);
		for (int i = 0; i < 3; i++)
			sun[i] = flat[i] * cosf(minElevation) + up[i] * sinf(minElevation);
	}

	// The reach for the next frame. It moves a little at a time, so that the edge is not seen to jump.
	const size_t cast = casters.size() / 15;
	if (cast > LIVE_BUDGET)
		reach_ = std::max(LIVE_MIN_REACH, reach_ - 0.02f);
	else if (cast < LIVE_BUDGET * 3 / 4)
		reach_ = std::min(1.0f, reach_ + 0.005f);

	// For the relief of the next frame.
	memcpy(liveSun_, sun, sizeof(liveSun_));

	float right[3], lightUp[3];
	const float *ref = up;
	right[0] = sun[1] * ref[2] - sun[2] * ref[1];
	right[1] = sun[2] * ref[0] - sun[0] * ref[2];
	right[2] = sun[0] * ref[1] - sun[1] * ref[0];
	if (Dot(right, right) < 0.0001f) {
		right[0] = 1.0f;
		right[1] = right[2] = 0.0f;
	}
	Normalize(right);
	lightUp[0] = sun[1] * right[2] - sun[2] * right[1];
	lightUp[1] = sun[2] * right[0] - sun[0] * right[2];
	lightUp[2] = sun[0] * right[1] - sun[1] * right[0];
	const float *axes[3] = { right, lightUp, sun };
	// Both boxes sit ahead of the camera and take the same casters.
	const float areas[2] = { LIVE_AREA, LIVE_FAR_AREA };
	const int sizes[2] = { LIVE_SHADOW_SIZE, LIVE_FAR_SIZE };
	Draw::Framebuffer *const maps[2] = { modelShadow_, farShadow_ };
	float light[2][16];
	float depths[2];
	const size_t total = casters.size() / 5;
	// Where the camera is in the world, as far as driving lets us know. The view may be pulled back from
	// where the game has it.
	const float back = proj_[11] < 0.0f ? gstate_c.cameraPullback : -gstate_c.cameraPullback;
	double camera[3]{};
	for (int i = 0; i < 3; i++)
		camera[i] = travel_[i] + view_[i * 3 + 2] * back;
	const double now = CoreTiming::GetGlobalTimeUs() * 0.000001;
	bool drawFar = true;
	if (driving_ && farValid_) {
		double way = 0.0;
		float facing = 0.0f;
		for (int i = 0; i < 3; i++) {
			way += (camera[i] - farCamera_[i]) * (camera[i] - farCamera_[i]);
			facing += view_[i * 3 + 2] * farView_[i * 3 + 2];
		}
		drawFar = way > FAR_KEEP_DISTANCE * FAR_KEEP_DISTANCE || facing < FAR_KEEP_TURN || now - farTime_ > FAR_KEEP_SECONDS;
	}
	// Each map gets only what it needs: the sharp one what reaches into its box, the wide one what
	// reaches out of it, since ground inside that box is shaded from the sharp map. Both are gathered
	// by texture, so that what can be drawn in one go is.
	std::vector<size_t> &order = casterOrder_;
	order.resize(batches.size());
	for (size_t b = 0; b < order.size(); b++)
		order[b] = b;
	std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
		if (batches[a].texture != batches[b].texture)
			return std::less<GLRTexture *>()(batches[a].texture, batches[b].texture);
		if (batches[a].alphaRef != batches[b].alphaRef)
			return batches[a].alphaRef < batches[b].alphaRef;
		return a < b;
	});
	// Written through pointers, into buffers that only ever grow.
	if (nearCasters_.size() < casters.size()) {
		nearCasters_.resize(casters.size());
		wideCasters_.resize(casters.size());
	}
	float *nearOut = nearCasters_.data(), *wideOut = wideCasters_.data();
	std::vector<CasterRange> *ranges = casterRanges_;
	ranges[0].clear();
	ranges[1].clear();
	// Smaller than a texel of the wide map, so it would hardly mark it.
	const float speck = LIVE_FAR_AREA / LIVE_FAR_SIZE;
	{
		const float center[3] = { 0.0f, 0.0f, -areas[0] * 0.4f };
		const float cx = Dot(center, right), cy = Dot(center, lightUp), half = areas[0] * 0.5f;
		// Short of the edge by more than the filtering reaches.
		const float inner = half - areas[0] * 0.025f;
		auto close = [&](int m, size_t from, const CasterBatch &batch) {
			const float *base = m == 0 ? nearCasters_.data() : wideCasters_.data();
			const size_t end = (size_t)((m == 0 ? nearOut : wideOut) - base) / 5;
			if (end == from)
				return;
			if (!ranges[m].empty() && ranges[m].back().texture == batch.texture && ranges[m].back().alphaRef == batch.alphaRef)
				ranges[m].back().end = end;
			else
				ranges[m].push_back({ from, end, batch.texture, batch.alphaRef });
		};
		for (size_t b : order) {
			const size_t nearFrom = (size_t)(nearOut - nearCasters_.data()) / 5;
			const size_t wideFrom = (size_t)(wideOut - wideCasters_.data()) / 5;
			const size_t end = b + 1 < batches.size() ? batches[b + 1].first : total;
			for (size_t first = batches[b].first; first + 3 <= end; first += 3) {
				const float *t = &casters[first * 5];
				const float x0 = Dot(t, right), x1 = Dot(t + 5, right), x2 = Dot(t + 10, right);
				const float y0 = Dot(t, lightUp), y1 = Dot(t + 5, lightUp), y2 = Dot(t + 10, lightUp);
				const float minX = std::min({ x0, x1, x2 }) - cx, maxX = std::max({ x0, x1, x2 }) - cx;
				const float minY = std::min({ y0, y1, y2 }) - cy, maxY = std::max({ y0, y1, y2 }) - cy;
				if (maxX >= -half && minX <= half && maxY >= -half && minY <= half) {
					memcpy(nearOut, t, 15 * sizeof(float));
					nearOut += 15;
				}
				// While the wide map is kept, what moves stays out of it.
				if (drawFar && !(driving_ && batches[b].moves) && (minX < -inner || maxX > inner || minY < -inner || maxY > inner) && (maxX - minX >= speck || maxY - minY >= speck)) {
					memcpy(wideOut, t, 15 * sizeof(float));
					wideOut += 15;
				}
			}
			close(0, nearFrom, batches[b]);
			close(1, wideFrom, batches[b]);
		}
	}
	for (int m = 0; m < (drawFar ? 2 : 1); m++) {
		const float center[3] = { 0.0f, 0.0f, -areas[m] * 0.4f };
		const float half[3] = { areas[m] * 0.5f, areas[m] * 0.5f, areas[m] };
		float lo[3], hi[3];
		for (int k = 0; k < 3; k++) {
			lo[k] = Dot(center, axes[k]) - half[k];
			hi[k] = Dot(center, axes[k]) + half[k];
		}
		CasterUB ub{};
		SetLightView(lo, hi, axes, ub.light);
		memcpy(light[m], ub.light, sizeof(light[m]));
		depths[m] = hi[2] - lo[2];

		draw->BindFramebufferAsRenderTarget(maps[m], { RPAction::CLEAR, RPAction::CLEAR, RPAction::CLEAR, 0, 1.0f }, "remaster_live");
		Viewport viewport{ 0.0f, 0.0f, (float)sizes[m], (float)sizes[m], 0.0f, 1.0f };
		draw->SetViewport(viewport);
		draw->SetScissorRect(0, 0, sizes[m], sizes[m]);
		EraseShadowMap(draw);
		draw->BindPipeline(caster_);
		for (size_t b = 0; b < ranges[m].size(); b++) {
			const size_t begin = ranges[m][b].first;
			const size_t end = ranges[m][b].end;
			const std::vector<float> &source = m == 0 ? nearCasters_ : wideCasters_;
			ub.alphaTest[0] = ranges[m][b].alphaRef;
			if (ranges[m][b].texture) {
				// The game's own texture, so leaves and fences shade in their shape.
				render->BindTexture(0, ranges[m][b].texture);
				render->SetTextureSampler(0, GL_REPEAT, GL_REPEAT, GL_LINEAR, GL_LINEAR, 0.0f);
			}
			draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
			for (size_t first = begin; first < end; first += 6000)
				draw->DrawUP(&source[first * 5], (int)std::min(end - first, (size_t)6000));
		}
	}

	if (drawFar) {
		memcpy(farLight_, light[1], sizeof(farLight_));
		memcpy(farView_, view_, sizeof(farView_));
		memcpy(farCamera_, camera, sizeof(farCamera_));
		farDepth_ = depths[1];
		farTime_ = now;
		farValid_ = driving_;
	} else {
		// From this frame's camera space to that of the frame the map was drawn in, then into the map.
		float step[16]{};
		for (int k = 0; k < 3; k++) {
			for (int j = 0; j < 3; j++) {
				for (int i = 0; i < 3; i++)
					step[j * 4 + k] += farView_[i * 3 + k] * view_[i * 3 + j];
			}
			for (int i = 0; i < 3; i++)
				step[12 + k] += farView_[i * 3 + k] * (float)(camera[i] - farCamera_[i]);
		}
		step[15] = 1.0f;
		for (int col = 0; col < 4; col++) {
			for (int row = 0; row < 4; row++) {
				light[1][col * 4 + row] = 0.0f;
				for (int k = 0; k < 4; k++)
					light[1][col * 4 + row] += farLight_[k * 4 + row] * step[col * 4 + k];
			}
		}
		depths[1] = farDepth_;
	}

	draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::DEPTH_BIT, FB_BLIT_NEAREST, "remaster_depth");
	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);
	GroundUB ground{};
	memcpy(ground.light, light[0], sizeof(ground.light));
	memcpy(ground.lightFar, light[1], sizeof(ground.lightFar));
	ground.zrow[0] = proj_[10]; ground.zrow[1] = proj_[14]; ground.zrow[2] = proj_[11]; ground.zrow[3] = proj_[15];
	ground.vpz[0] = zCenter_; ground.vpz[1] = zScale_; ground.vpz[2] = LIVE_SHADOW;
	ground.vpz[3] = LIVE_AREA * 0.0015f / depths[0];
	ground.proj[0] = proj_[0]; ground.proj[1] = proj_[5]; ground.proj[2] = proj_[8]; ground.proj[3] = proj_[9];
	ground.screen[0] = w / scale / vpXScale_; ground.screen[1] = (offsetX_ - vpXCenter_) / vpXScale_;
	ground.screen[2] = h / scale / vpYScale_; ground.screen[3] = (offsetY_ - vpYCenter_) / vpYScale_;
	ground.region[0] = regionW / w; ground.region[1] = regionH / h;
	ground.params[0] = 1.2f / LIVE_SHADOW_SIZE;
	ground.params[1] = LIVE_FAR_AREA * reach_ * 0.6f;
	ground.params[2] = LIVE_FAR_AREA * reach_ * 0.85f;
	ground.params[3] = LIVE_AREA * 0.0015f;
	memcpy(ground.up, up, sizeof(up));
	ground.far[0] = 1.0f / LIVE_FAR_SIZE;
	ground.far[1] = LIVE_FAR_AREA * 0.0015f / depths[1];
	ground.far[2] = LIVE_FAR_AREA * 0.0015f;

	static const float triangle[] = {
		-1.0f, -1.0f, 0.0f, 0.0f,
		 3.0f, -1.0f, 2.0f, 0.0f,
		-1.0f,  3.0f, 0.0f, 2.0f,
	};
	draw->BindFramebufferAsRenderTarget(vfb->fbo, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, "remaster_ground");
	draw->SetViewport({ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f });
	draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
	draw->BindPipeline(ground_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
	draw->BindSamplerStates(0, 1, &nearest_);
	GLRFramebuffer *shadow = (GLRFramebuffer *)draw->GetNativeObject(NativeObject::FRAMEBUFFER, modelShadow_);
	render->BindFramebufferAsTexture(shadow, 1, GL_DEPTH_BUFFER_BIT);
	render->SetTextureSampler(1, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_LINEAR, GL_LINEAR, 0.0f);
	render->SetTextureDepthCompare(1);
	GLRFramebuffer *wide = (GLRFramebuffer *)draw->GetNativeObject(NativeObject::FRAMEBUFFER, farShadow_);
	render->BindFramebufferAsTexture(wide, 2, GL_DEPTH_BUFFER_BIT);
	render->SetTextureSampler(2, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_LINEAR, GL_LINEAR, 0.0f);
	render->SetTextureDepthCompare(2);
	draw->UpdateDynamicUniformBuffer(&ground, sizeof(ground));
	draw->DrawUP(triangle, 3);

	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster live shadows");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}

void RemasterGLES::RememberViewport() {
	vpXScale_ = gstate.getViewportXScale();
	vpYScale_ = gstate.getViewportYScale();
	vpXCenter_ = gstate.getViewportXCenter();
	vpYCenter_ = gstate.getViewportYCenter();
	offsetX_ = gstate.getOffsetX();
	offsetY_ = gstate.getOffsetY();
}

// The motes live in the world, so the camera moves through them. They are projected here and drawn as small squares.
bool RemasterGLES::ApplyDust(Draw::DrawContext *draw, FramebufferManagerCommon *fbman, bool copied) {
	using namespace Draw;
	VirtualFramebuffer *vfb = fbman->GetCurrentRenderVFB();
	if (failed_ || !vfb || !vfb->fbo || zScale_ == 0.0f || proj_[0] == 0.0f || proj_[11] == 0.0f || vpXScale_ == 0.0f || vpYScale_ == 0.0f)
		return false;
	if (!caster_ && !CreateObjects(draw)) {
		failed_ = true;
		return false;
	}
	int w, h;
	float scale;
	if (!PrepareCopy(draw, vfb, &w, &h, &scale))
		return false;

	float camera[3];
	for (int k = 0; k < 3; k++)
		camera[k] = -Dot(&view_[k * 3], &view_[9]);
	const double time = time_now_d();
	std::vector<float> quads;
	const bool snow = Snowing();
	if (snow)
		roofMap_ = maps_[activeMap_].get();
	const int count = snow ? SNOW_COUNT : DUST_COUNT;
	// Where they have faded to nothing, near and far: those are not worth drawing.
	const float farEnd = snow ? 18.0f : 14.0f;
	const float box = snow ? SNOW_BOX : DUST_BOX;
	quads.reserve(count * 30);
	const float wobble = (float)fmod(time * 0.8, 6.283185307179586);
	u32 seed = 1;
	auto next = [&seed]() {
		seed = seed * 1664525u + 1013904223u;
		return (float)(seed >> 8) / 16777216.0f;
	};
	for (int i = 0; i < count; i++) {
		float offset[3];
		for (int k = 0; k < 3; k++) {
			// Each drifts its own way, slowly, with a little wandering.
			const float start = next() * box;
			float speed = (next() - 0.5f) * 0.5f;
			// Snow falls (+Y is down in Elite Squadron) and the wind carries it along X.
			if (snow)
				speed = SNOW_PACE * (speed * 0.8f + (k == 1 ? 1.6f : (k == 0 ? 0.9f : 0.0f)));
			const float phase = next() * 6.2831853f;
			// In double until wrapped into the box around the camera.
			const double from = start + time * speed + 0.15f * sinf(wobble + phase) - camera[k];
			offset[k] = (float)(from - box * floor(from / box + 0.5));
		}
		const float size = (snow ? SNOW_RADIUS : DUST_RADIUS) * (0.5f + next());
		float v[3];
		for (int k = 0; k < 3; k++)
			v[k] = view_[k] * offset[0] + view_[3 + k] * offset[1] + view_[6 + k] * offset[2];
		const float cw = proj_[11] * v[2];
		if (cw < 0.5f || -v[2] <= 1.0f || -v[2] >= farEnd)
			continue;
		// To the PSP screen, then to this render target.
		const float sx = (proj_[0] * v[0] + proj_[8] * v[2]) / cw * vpXScale_ + vpXCenter_ - offsetX_;
		const float sy = (proj_[5] * v[1] + proj_[9] * v[2]) / cw * vpYScale_ + vpYCenter_ - offsetY_;
		// Never smaller than most of a PSP pixel, or they shimmer away.
		const float radius = std::max(0.7f, size * proj_[0] * std::fabs(vpXScale_) / cw);
		if (sx < -radius || sy < -radius || sx > vfb->width + radius || sy > vfb->height + radius)
			continue;
		// Last, as it is only worth asking about those in view.
		if (snow) {
			const float position[3] = { camera[0] + offset[0], camera[1] + offset[1], camera[2] + offset[2] };
			if (Sheltered(position))
				continue;
		}
		const float x = sx / vfb->width * 2.0f - 1.0f, y = sy / vfb->height * 2.0f - 1.0f;
		const float rx = radius / vfb->width * 2.0f, ry = radius / vfb->height * 2.0f;
		static const float corners[6][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 } };
		for (const auto &c : corners) {
			const float vertex[5] = { x + c[0] * rx, y + c[1] * ry, v[2], c[0], c[1] };
			quads.insert(quads.end(), vertex, vertex + 5);
		}
	}
	if (quads.empty())
		return false;

	// The blur, when it ran, has just taken both copies. The color is only read for the dust, and copying
	// a whole picture costs a good deal on a phone.
	if (!copied) {
		if (!snow)
			draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::COLOR_BIT, FB_BLIT_NEAREST, "remaster_color");
		draw->BlitFramebuffer(vfb->fbo, 0, 0, w, h, copy_, 0, 0, w, h, Aspect::DEPTH_BIT, FB_BLIT_NEAREST, "remaster_depth");
	}
	const float regionW = std::min((float)w, vfb->width * scale);
	const float regionH = std::min((float)h, vfb->height * scale);
	DustUB ub{};
	ub.zrow[0] = proj_[10]; ub.zrow[1] = proj_[14]; ub.zrow[2] = proj_[11]; ub.zrow[3] = proj_[15];
	ub.vpz[0] = zCenter_; ub.vpz[1] = zScale_;
	ub.color[0] = 1.0f; ub.color[1] = 0.94f; ub.color[2] = 0.78f; ub.color[3] = 1.0f;
	ub.range[0] = 10.0f; ub.range[1] = farEnd;
	ub.range[2] = 0.3f; ub.range[3] = 0.55f;
	if (snow) {
		ub.color[0] = 0.94f; ub.color[1] = 0.96f; ub.color[2] = 1.0f; ub.color[3] = 1.0f;
		ub.range[0] = 13.0f; ub.range[1] = farEnd;
		ub.range[2] = 1.0f; ub.range[3] = 1.0f;
	}
	ub.region[0] = regionW / w; ub.region[1] = regionH / h;

	draw->BindFramebufferAsRenderTarget(vfb->fbo, { RPAction::KEEP, RPAction::KEEP, RPAction::KEEP }, "remaster_dust");
	draw->SetViewport({ 0.0f, 0.0f, regionW, regionH, 0.0f, 1.0f });
	draw->SetScissorRect(0, 0, (int)regionW, (int)regionH);
	draw->BindPipeline(dust_);
	draw->BindFramebufferAsTexture(copy_, 0, Aspect::DEPTH_BIT, 0);
	draw->BindFramebufferAsTexture(copy_, 1, Aspect::COLOR_BIT, 0);
	draw->BindSamplerStates(0, 1, &nearest_);
	draw->BindSamplerStates(1, 1, &nearest_);
	draw->UpdateDynamicUniformBuffer(&ub, sizeof(ub));
	draw->DrawUP(quads.data(), (int)(quads.size() / 5));

	draw->BindTexture(1, nullptr);
	draw->BindTexture(0, nullptr);
	draw->Invalidate(InvalidationFlags::CACHED_RENDER_STATE);
	fbman->RebindFramebuffer("after remaster dust");
	gstate_c.Dirty(DIRTY_ALL_RENDER_STATE);
	return true;
}

// The two corners of a single 2D rectangle, or false for anything else.
static bool RectCorners(const void *verts, int stride, int vertexCount, const int16_t **a, const int16_t **b) {
	if (!gstate.isModeThrough() || vertexCount != 2 || stride < 6)
		return false;
	if ((gstate.vertType & (GE_VTYPE_POS_MASK | GE_VTYPE_COL_MASK | GE_VTYPE_IDX_MASK)) != GE_VTYPE_POS_16BIT)
		return false;
	// The position comes last.
	*a = (const int16_t *)((const uint8_t *)verts + stride - 6);
	*b = (const int16_t *)((const uint8_t *)verts + 2 * stride - 6);
	return true;
}

// A small square picture near the top of the screen, from a 64x64 texture.
static bool IsTeamEmblem(const void *verts, int stride, int vertexCount) {
	const int16_t *a, *b;
	if (!RectCorners(verts, stride, vertexCount, &a, &b))
		return false;
	if (!gstate.isTextureMapEnabled() || gstate.getTextureWidth(0) != 64 || gstate.getTextureHeight(0) != 64)
		return false;
	const int width = std::abs(b[0] - a[0]);
	return width >= 20 && width <= 32 && std::max(a[1], b[1]) <= 48;
}

// The strip of bars that runs across the screen where one picks the area to start in.
static bool IsAreaScreen(const void *verts, int stride, int vertexCount) {
	const int16_t *a, *b;
	if (!RectCorners(verts, stride, vertexCount, &a, &b))
		return false;
	if (!gstate.isTextureMapEnabled() || gstate.getTextureWidth(0) != 64 || gstate.getTextureHeight(0) != 64)
		return false;
	// It moves up and down, so only its size counts.
	const int height = std::abs(b[1] - a[1]);
	return std::abs(b[0] - a[0]) >= 480 && height >= 30 && height <= 60;
}

// A see-through black rectangle over the whole screen.
static bool IsMenuShade(const void *verts, int stride, int vertexCount) {
	const int16_t *a, *b;
	if (!RectCorners(verts, stride, vertexCount, &a, &b))
		return false;
	if (gstate.isTextureMapEnabled() || !gstate.isAlphaBlendEnabled())
		return false;
	if ((gstate.materialambient & 0xffffff) != 0 || (gstate.materialalpha & 0xff) != MENU_SHADE_ALPHA)
		return false;
	return std::abs(b[0] - a[0]) >= 480 && std::abs(b[1] - a[1]) >= 272;
}

bool RemasterGLES::LevelInView() const {
	// Long enough to glance at the sky, short enough that nothing lingers over a menu.
	return activeMap_ >= 0 && gpuStats.totals.numFlips - levelFlip_ <= 20;
}

bool RemasterGLES::AirAround() const {
	if (!LevelInView())
		return false;
	if (ActiveMapIs("in"))
		return true;
	if (!ActiveMapIs("gr") || gpuStats.totals.numFlips - spaceFlip_ <= 20)
		return false;
	// Flying far above everything the level has, on the way to space. Up is -Y.
	const float height = Dot(&view_[3], &view_[9]);
	return height < -maps_[activeMap_]->lo[1] + 30.0f;
}

bool RemasterGLES::Snowing() const {
	// Level files are named after the planet, then "gr" for the ground outside.
	return LevelInView() && ActiveMapIs("gr") && (startsWithNoCase(maps_[activeMap_]->name, "hot") || startsWithNoCase(maps_[activeMap_]->name, "hth"));
}

bool RemasterGLES::Sheltered(const float *position) const {
	if (!roofMap_ || roofMap_->roofs.empty())
		return false;
	const RemasterMap &map = *roofMap_;
	const int x = (int)floorf(position[0] - map.lo[0]), z = (int)floorf(position[2] - map.lo[2]);
	if (x < 0 || z < 0 || x >= map.roofWidth || z >= map.roofDepth)
		return false;
	return -position[1] < map.roofs[(size_t)z * map.roofWidth + x] - 0.3f;
}

int RemasterGLES::SkinKind() const {
	if (!LevelInView() || !ActiveMapIs("gr"))
		return 0;
	if (Snowing())
		return 1;
	return startsWithNoCase(maps_[activeMap_]->name, "ttn") ? 2 : 0;
}

// Random values on a 256 by 256 lattice. Green repeats red shifted by (37, 17), the step between layers.
void RemasterGLES::CreateNoise(Draw::DrawContext *draw) {
	std::vector<uint8_t> data(256 * 256 * 4, 255);
	uint32_t seed = 0x9e3779b9;
	for (size_t i = 0; i < 256 * 256; i++) {
		seed ^= seed << 13;
		seed ^= seed >> 17;
		seed ^= seed << 5;
		data[i * 4] = (uint8_t)(seed >> 24);
	}
	for (int y = 0; y < 256; y++) {
		for (int x = 0; x < 256; x++)
			data[(y * 256 + x) * 4 + 1] = data[(((y + 17) & 255) * 256 + ((x + 37) & 255)) * 4];
	}
	Draw::TextureDesc desc{};
	desc.type = Draw::TextureType::LINEAR2D;
	desc.format = Draw::DataFormat::R8G8B8A8_UNORM;
	desc.width = 256;
	desc.height = 256;
	desc.depth = 1;
	desc.mipLevels = 1;
	desc.tag = "remaster_noise";
	desc.initData.push_back(data.data());
	noise_ = draw->CreateTexture(desc);
}

void RemasterGLES::ApplySkin(Draw::DrawContext *draw, GLRenderManager *render, LinkedShader *program) {
	float skin[4]{};
	float up[4]{};
	// Characters and vehicles get what the planet has. Buildings only take snow, and grass none.
	const bool grass = gstate.isAlphaTestEnabled() && !gstate.isAlphaBlendEnabled();
	if (g_Config.bRemaster && receiver_ == Receiver::MODEL)
		skin[0] = (float)SkinKind();
	else if (g_Config.bRemaster && receiver_ == Receiver::SCENERY && !grass && SkinKind() == 1)
		skin[0] = 3.0f;
	if (skin[0] > 2.5f) {
		for (int k = 0; k < 3; k++)
			up[k] = -view_[3 + k];
	} else if (skin[0] > 0.0f) {
		// World up is -Y; rotate it into camera space with the main camera.
		for (int k = 0; k < 3; k++)
			up[k] = -view_[3 + k];
		// The lowest point around this part of the model, to measure height from.
		float ground = 1e9f;
		for (int dx = -1; dx <= 1; dx++) {
			for (int dz = -1; dz <= 1; dz++) {
				auto found = feet_.find(FootCell(modelCenter_[0], modelCenter_[2], dx, dz));
				if (found != feet_.end())
					ground = std::min(ground, found->second);
			}
		}
		// Unknown on the first frame: count it as high up.
		up[3] = ground < 1e8f ? -Dot(up, &view_[9]) - ground : 1e3f;
		// How heavily it settles. Vehicles are large and take much less.
		skin[1] = 1.0f;
		for (int dx = -1; dx <= 1 && skin[0] > 1.5f; dx++) {
			for (int dz = -1; dz <= 1; dz++) {
				if (wide_.count(FootCell(modelCenter_[0], modelCenter_[2], dx, dz)))
					skin[1] = 0.35f;
			}
		}
		// Indoors it hardly reaches.
		if (activeMap_ >= 0) {
			roofMap_ = maps_[activeMap_].get();
			if (Sheltered(modelCenter_))
				skin[1] *= 0.15f;
		}
	}
	if (skin[0] > 0.0f) {
		if (!noise_)
			CreateNoise(draw);
		if (noise_) {
			render->BindTexture(NOISE_SLOT, (GLRTexture *)draw->GetNativeObject(Draw::NativeObject::TEXTURE_VIEW, noise_));
			render->SetTextureSampler(NOISE_SLOT, GL_REPEAT, GL_REPEAT, GL_LINEAR, GL_LINEAR, 0.0f);
		}
	}
	render->SetUniformF(&program->u_remSkin, 4, skin);
	render->SetUniformF(&program->u_remSkinUp, 4, up);
}
