// 2.5D output method: draws the PPU's frame as a tilted, lit diorama.
// Terrain = the background without sprites, displaced by heights derived from the game's tile
// attributes. Sprites = upright quads facing the camera. BG3 (HUD/text) stays flat, composited in the post pass.
// Reads PPU state and game RAM only; never writes game state.
#include "third_party/gl_core/gl_core_3_1.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "types.h"
#include "util.h"
#include "config.h"
#include "zelda_rtl.h"
#include "variables.h"
#include "dungeon.h"
#include "tile_detect.h"
#include "snes/ppu.h"

#define CODE(...) "#version 330 core\n" #__VA_ARGS__
#define GLSL(...) #__VA_ARGS__

enum { kMaxLights = 16, kMaxBlobs = 32 };
// Point lights (torches, fire): warm glow that fades out at the light's radius.
#define LIGHTS_GLSL GLSL( \
  uniform int uNumLights; \
  uniform vec4 uLightPos[16]; \
  uniform vec3 uLightColor[16]; \
  vec3 PointLights(vec3 p, vec3 n) { \
    vec3 sum = vec3(0.0); \
    for (int i = 0; i < uNumLights; i++) { \
      vec3 d = uLightPos[i].xyz - p; \
      float att = clamp(1.0 - length(d) / uLightPos[i].w, 0.0, 1.0); \
      sum += uLightColor[i] * att * att * (0.4 + 0.6 * max(dot(n, normalize(d)), 0.0)); \
    } \
    return sum; \
  } \
)

void OpenGLRenderer_Create(struct RendererFuncs *funcs, bool use_opengl_es);

enum { kLayerBg3 = 2, kLayerObj = 4, kLayerShadow = 7, kMaxQuads = 128 };

// OAM chars of the game's shadow sprites (sprites: 0x6c large, 0x38 small; Link: 0x6c, 0x28 when
// in the air, 0x6e/0x7e). The PPU tags their pixels, so they lie flat instead of standing up.
static uint8 g_obj_tags[512];

static struct RendererFuncs g_flat;
static SDL_Window *g_window;
static bool g_enabled = true, g_use_3d;
// 0 = flat, 1 = 2.5D. Eases between them: tilt and heights grow from the flat view.
static float g_mix;
static float Lift() { return g_mix * g_mix * (3 - 2 * g_mix); }
static uint8 *g_pixels, *g_bg_only, *g_layer;
static int16 *g_height;  // per tile: height at top/bottom edge, shift at top/bottom edge
static int g_w, g_h, g_alloc_w, g_alloc_h, g_tw, g_th;  // g_tw/g_th: height grid incl. margin
static float g_frac_x, g_frac_y;
static GLuint g_prog_terrain, g_prog_sprite, g_prog_post;
static GLuint g_tex_color, g_tex_bg, g_tex_layer, g_tex_height, g_tex_attr, g_tex_flat;
static GLuint g_fbo, g_fbo_color, g_fbo_depth;
static int g_fbo_w, g_fbo_h;
static GLuint g_mesh_vao, g_mesh_vbo, g_mesh_ibo, g_mesh_count;
static GLuint g_quad_vao, g_sprite_vao, g_sprite_vbo;

// Height offset in world pixels for each tile attribute (see TileDetect_ExecuteInner).
// Walls (16) and ledges are barriers between walkable regions; the rest is an offset from
// the region's ground level. This is the calibration knob: tune by eye.
static int8 g_attr_height[256];

static void InitHeightTable() {
  static const uint8 kWall[] = { 0x01, 0x02, 0x03, 0x26, 0x27, 0x43,
    0x10, 0x11, 0x12, 0x13, 0x18, 0x19, 0x1a, 0x1b };  // solid and diagonal walls
  static const uint8 kLow[] = { 0x46, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,  // plaque, liftables, rocks
    0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d };  // chests
  for (size_t i = 0; i < countof(kWall); i++) g_attr_height[kWall[i]] = 16;
  for (size_t i = 0; i < countof(kLow); i++) g_attr_height[kLow[i]] = 8;
  g_attr_height[0x08] = -6;  // deep water
  g_attr_height[0x09] = -2;  // shallow water
  g_attr_height[0x20] = -24;  // pit
  for (int i = 0xb0; i <= 0xbd; i++) g_attr_height[i] = -24;
}

static uint8 TileAttr(int wx, int wy) {
  if (player_is_indoors) {
    // Same lookup as TileDetection_Execute, without its side effects.
    uint8 attr = dung_bg2_attr_table[((wy & 0x1f8) << 3) + ((wx & 0x1f8) >> 3) + (link_is_on_lower_level ? 0x1000 : 0)];
    return (attr == 0x04 || attr == 0x0b || (attr >= 0x6c && attr <= 0x6f)) ? 0x01 : attr;  // solid only indoors
  }
  return Overworld_GetTileAttributeAtLocation(wx >> 3, wy);
}

static bool IsLedge(uint8 a) { return a >= 0x28 && a <= 0x2f; }
static bool IsBarrier(uint8 a) { return g_attr_height[a] >= 16 || IsLedge(a); }

// Ground levels: tiles split into walkable regions separated by barriers. Scanning each column,
// a barrier run between two regions says which one is higher: ledges by their direction
// (0x28 drops north, 0x29 drops south), and a cliff face of 2+ tiles means the region above it
// is higher by the face height. Those differences are solved into one level per region, and
// the cliff faces become ramps between the two levels.
// The art is a 3/4 view: something h pixels high is drawn h pixels further up the screen. So
// each point also moves h toward the camera ("shift"). A cliff face that is n tiles tall on
// screen and 8n high then stands exactly vertical, with its painted face on it.
// Only the area around the screen is analyzed, so levels found earlier are kept per world tile
// (g_level_cache) and pin each group of regions, so ground already seen doesn't jump when a
// cliff scrolls into view.
// kMargin: extra tiles analyzed around the screen. kExtend: terrain drawn past the screen edge,
// which fills the gaps uncovered when the ground there is lower than Link.
// kMaxDrop/kMaxRise: levels are capped around Link; long chains of guesses add up otherwise.
enum { kExtend = 64, kMaxDrop = 24, kMaxRise = 32, kMinRegion = 4, kMargin = 12, kGridMax = 96 * 64, kMaxEdges = 256, kMaxRuns = 1024, kRegionNone = -1 };

typedef struct LevelEdge { int16 a, b; int sum, n; } LevelEdge;  // level(a) - level(b) ~ sum / n
typedef struct Ramp { int16 x, y0, y1, a, b; } Ramp;

static uint8 g_grid_attr[kGridMax];
static int16 g_grid_region[kGridMax], g_grid_top[kGridMax], g_grid_bot[kGridMax], g_grid_shift[kGridMax];
static int16 g_grid_shift_bot[kGridMax];  // shift at the tile's bottom edge (g_grid_shift: top edge)
static int16 g_stack[kGridMax], g_region_level[kGridMax], g_region_size[kGridMax];
static LevelEdge g_edges[kMaxEdges];
static Ramp g_ramps[kMaxRuns];
static float g_cam_level;  // ground level under Link, eased; the camera follows it

static void AddEdge(int *n, int a, int b, int d) {
  for (int i = 0; i < *n; i++) {
    LevelEdge *e = &g_edges[i];
    if (e->a == a && e->b == b) { e->sum += d, e->n++; return; }
    if (e->a == b && e->b == a) { e->sum -= d, e->n++; return; }
  }
  if (*n < kMaxEdges)
    g_edges[(*n)++] = (LevelEdge){ (int16)a, (int16)b, d, 1 };
}

static int LabelRegions(int gw, int gh) {
  int regions = 0;
  for (int i = 0; i < gw * gh; i++)
    g_grid_region[i] = kRegionNone;
  for (int i = 0; i < gw * gh; i++) {
    if (g_grid_region[i] != kRegionNone || IsBarrier(g_grid_attr[i]))
      continue;
    int sp = 0;
    g_region_size[regions] = 0;
    g_grid_region[i] = (int16)regions;
    g_stack[sp++] = (int16)i;
    while (sp) {
      int t = g_stack[--sp], x = t % gw, y = t / gw;
      g_region_size[regions]++;
      int nb[4] = { x > 0 ? t - 1 : -1, x < gw - 1 ? t + 1 : -1, y > 0 ? t - gw : -1, y < gh - 1 ? t + gw : -1 };
      for (int k = 0; k < 4; k++) {
        if (nb[k] >= 0 && g_grid_region[nb[k]] == kRegionNone && !IsBarrier(g_grid_attr[nb[k]])) {
          g_grid_region[nb[k]] = (int16)regions;
          g_stack[sp++] = (int16)nb[k];
        }
      }
    }
    regions++;
  }
  return regions;
}

// Levels found in earlier frames, per world tile over 8192 px (the overworld, or the grid of
// dungeon rooms). Cleared when the coordinate space changes: indoors/outdoors, light/dark
// world, dungeon layer.
enum { kCacheTiles = 1024, kVotes = 4 };
static int16 g_level_cache[kCacheTiles * kCacheTiles];
static int g_cache_key = -1;
static int16 g_region_group[kGridMax], g_group_base[kGridMax];
static int16 g_vote_d[kGridMax][kVotes], g_vote_n[kGridMax][kVotes];

static int16 *CachedLevel(int tx, int ty) {
  return &g_level_cache[(ty & (kCacheTiles - 1)) * kCacheTiles + (tx & (kCacheTiles - 1))];
}

// Breadth-first over the level edges gives each connected group its relative levels. The group
// is then placed where most of its tiles were seen before. A group never seen has its largest
// region (usually the main floor) placed at the camera's level, level with the ground Link is on.
// (Clamped so the levels can't creep towards the int16 limit over a long session.)
static void SolveLevels(int regions, int nedges, int tx0, int ty0, int gw, int gh) {
  for (int r = 0; r < regions; r++)
    g_region_level[r] = INT16_MIN;
  for (int root = 0; root < regions; root++) {
    if (g_region_level[root] != INT16_MIN)
      continue;
    int head = 0, tail = 0, largest = root;
    g_region_level[root] = 0;
    g_stack[tail++] = (int16)root;
    while (head < tail) {
      int r = g_stack[head++];
      g_region_group[r] = (int16)root;
      for (int i = 0; i < nedges; i++) {
        LevelEdge *e = &g_edges[i];
        int other = e->a == r ? e->b : e->b == r ? e->a : -1;
        if (other < 0 || g_region_level[other] != INT16_MIN)
          continue;
        int d = e->sum / e->n;
        g_region_level[other] = (int16)(g_region_level[r] + (e->a == r ? -d : d));
        if (g_region_size[other] > g_region_size[largest]) largest = other;
        g_stack[tail++] = (int16)other;
      }
    }
    g_group_base[root] = g_region_level[largest];
    memset(g_vote_n[root], 0, sizeof(g_vote_n[root]));
  }
  for (int y = 0; y < gh; y++) {
    for (int x = 0; x < gw; x++) {
      int r = g_grid_region[y * gw + x], c = *CachedLevel(tx0 + x - kMargin, ty0 + y - kMargin);
      if (r == kRegionNone || c == INT16_MIN)
        continue;
      int g = g_region_group[r], d = c - g_region_level[r], k = 0;
      while (k < kVotes && g_vote_n[g][k] && g_vote_d[g][k] != d)
        k++;
      if (k < kVotes)
        g_vote_d[g][k] = (int16)d, g_vote_n[g][k]++;
    }
  }
  for (int r = 0; r < regions; r++) {
    int g = g_region_group[r], best = 0;
    for (int k = 1; k < kVotes; k++)
      if (g_vote_n[g][k] > g_vote_n[g][best]) best = k;
    g_region_level[r] += (int16)(g_vote_n[g][best] ? g_vote_d[g][best] : lroundf(fminf(fmaxf(g_cam_level, -8192), 8192)) - g_group_base[g]);
  }
}

static int g_scroll_x, g_scroll_y;

static void BuildHeightMap() {
  int wx0 = (int16)BG2HOFS_copy - g_zenv.ppu->extraLeftRight, wy0 = (int16)BG2VOFS_copy;
  int tx0 = wx0 >> 3, ty0 = wy0 >> 3;  // arithmetic shift = floor
  g_frac_x = (float)(wx0 - tx0 * 8);
  g_frac_y = (float)(wy0 - ty0 * 8);
  g_scroll_x = wx0, g_scroll_y = wy0;
  int gw = g_tw, gh = g_th;
  if (gw * gh > kGridMax)
    Die("2.5D height grid too small");
  for (int y = 0; y < gh; y++)
    for (int x = 0; x < gw; x++)
      g_grid_attr[y * gw + x] = TileAttr((tx0 + x - kMargin) * 8, (ty0 + y - kMargin) * 8);

  int regions = LabelRegions(gw, gh), nedges = 0, nramps = 0;
  for (int x = 0; x < gw; x++) {
    for (int y = 1; y < gh - 1; y++) {
      if (!IsBarrier(g_grid_attr[y * gw + x]) || IsBarrier(g_grid_attr[(y - 1) * gw + x]))
        continue;
      int y1 = y, ledge = 0;
      for (; y1 < gh - 1 && IsBarrier(g_grid_attr[y1 * gw + x]); y1++)
        if (g_grid_attr[y1 * gw + x] == 0x28 || g_grid_attr[y1 * gw + x] == 0x29)
          ledge = g_grid_attr[y1 * gw + x];
      int a = g_grid_region[(y - 1) * gw + x], b = g_grid_region[y1 * gw + x], n = y1 - y;
      // Tiny pockets between decorations say nothing reliable about levels.
      if (b != kRegionNone && a != b && g_region_size[a] >= kMinRegion && g_region_size[b] >= kMinRegion) {
        int d = ledge == 0x28 ? -8 * n : ledge == 0x29 || n >= 2 ? 8 * n : 0;
        if (d) {
          AddEdge(&nedges, a, b, d);
          if (nramps < kMaxRuns)
            g_ramps[nramps++] = (Ramp){ (int16)x, (int16)y, (int16)(y1 - 1), (int16)a, (int16)b };
        }
      }
      y = y1;
    }
  }
  int key = player_is_indoors ? 2 + (link_is_on_lower_level != 0) : (overworld_area_index & 0x40) != 0;
  if (key != g_cache_key) {
    g_cache_key = key;
    for (int i = 0; i < kCacheTiles * kCacheTiles; i++)
      g_level_cache[i] = INT16_MIN;
  }
  SolveLevels(regions, nedges, tx0, ty0, gw, gh);
  // Remember the solved levels; the caps and pocket fixes below are only for display.
  for (int y = 0; y < gh; y++)
    for (int x = 0; x < gw; x++)
      if (g_grid_region[y * gw + x] != kRegionNone)
        *CachedLevel(tx0 + x - kMargin, ty0 + y - kMargin) = g_region_level[g_grid_region[y * gw + x]];

  // Keep the ground Link stands on where the flat game would show it.
  int lx = ((link_x_coord + 8) >> 3) - tx0 + kMargin, ly = ((link_y_coord + 12) >> 3) - ty0 + kMargin;
  if (lx >= 0 && lx < gw && ly >= 0 && ly < gh && g_grid_region[ly * gw + lx] != kRegionNone) {
    float target = g_region_level[g_grid_region[ly * gw + lx]];
    g_cam_level = fabsf(target - g_cam_level) > 64 ? target : g_cam_level + (target - g_cam_level) * 0.15f;
  }
  // Cap levels around Link. Ground far below moves back and uncovers rows the screen never drew;
  // ground far above moves forward over what is in front of it.
  for (int r = 0; r < regions; r++)
    g_region_level[r] = (int16)IntMin(IntMax(g_region_level[r], (int)g_cam_level - kMaxDrop), (int)g_cam_level + kMaxRise);
  // Tiny pockets take the level of the ground below them (or above, at the bottom edge).
  for (int x = 0; x < gw; x++) {
    for (int y = 0; y < gh; y++) {
      int r = g_grid_region[y * gw + x];
      if (r == kRegionNone || g_region_size[r] >= kMinRegion)
        continue;
      for (int k = 1; k < gh; k++) {
        int yy = y + k < gh ? y + k : y - (k - (gh - 1 - y));
        int rr = yy >= 0 ? g_grid_region[yy * gw + x] : kRegionNone;
        if (rr != kRegionNone && g_region_size[rr] >= kMinRegion) { g_region_level[r] = g_region_level[rr]; break; }
      }
    }
  }

  // Walkable tiles: region level + offset. Plain obstacles: the ground below them + their height.
  for (int x = 0; x < gw; x++) {
    for (int y = 0; y < gh; y++) {
      int i = y * gw + x, h, base = 0;
      uint8 attr = g_grid_attr[i];
      if (!IsBarrier(attr)) {
        base = g_region_level[g_grid_region[i]];
        h = base + g_attr_height[attr];
      } else {
        for (int k = 1; k <= 6; k++) {
          int yy = y + k < gh ? y + k : -1, yu = y - k >= 0 ? y - k : -1;
          if (yy >= 0 && g_grid_region[yy * gw + x] != kRegionNone) { base = g_region_level[g_grid_region[yy * gw + x]]; break; }
          if (yu >= 0 && g_grid_region[yu * gw + x] != kRegionNone) { base = g_region_level[g_grid_region[yu * gw + x]]; break; }
        }
        h = base + (IsLedge(attr) ? 8 : 16);
      }
      g_grid_top[i] = g_grid_bot[i] = (int16)h;
      g_grid_shift[i] = g_grid_shift_bot[i] = (int16)base;  // objects sit on the ground; only the ground level shifts
    }
  }
  // Walls and other obstacles: in the 3/4 view their lowest rows are the painted front face.
  // Stand those rows up (shift = height, like cliff faces) and put the rows above on top of them.
  // The top's shift grows from the ground behind to the face height, so it meets both without
  // a gap. Runs with ledges belong to the cliff solver; ramps below override this.
  for (int x = 0; x < gw; x++) {
    for (int y = 0; y < gh; y++) {
      if (!IsBarrier(g_grid_attr[y * gw + x]) || (y > 0 && IsBarrier(g_grid_attr[(y - 1) * gw + x])))
        continue;
      int y1 = y;
      bool ledge = false;
      for (; y1 < gh && IsBarrier(g_grid_attr[y1 * gw + x]); y1++)
        ledge |= IsLedge(g_grid_attr[y1 * gw + x]);
      int below = y1 < gh ? g_grid_region[y1 * gw + x] : kRegionNone, n = y1 - y;
      if (!ledge && below != kRegionNone && n >= 2) {
        int face = n >= 4 ? 2 : 1, m = n - face, base = g_region_level[below], top = base + 8 * face;
        int behind = y > 0 && g_grid_region[(y - 1) * gw + x] != kRegionNone ? g_region_level[g_grid_region[(y - 1) * gw + x]] : base;
        for (int k = y; k < y1; k++) {
          int i = k * gw + x, j = y1 - 1 - k, t = k - y;  // j = 0: bottom row; t = 0: top row
          if (j < face) {
            g_grid_top[i] = (int16)(base + 8 * (j + 1));
            g_grid_bot[i] = (int16)(base + 8 * j);
            g_grid_shift[i] = INT16_MIN;
          } else {
            g_grid_top[i] = g_grid_bot[i] = (int16)top;
            g_grid_shift[i] = (int16)(behind + (top - behind) * t / m);
            g_grid_shift_bot[i] = (int16)(behind + (top - behind) * (t + 1) / m);
          }
        }
      }
      y = y1;
    }
  }
  for (int r = 0; r < nramps; r++) {
    Ramp *rp = &g_ramps[r];
    int ha = g_region_level[rp->a], hb = g_region_level[rp->b], n = rp->y1 - rp->y0 + 1;
    if (abs(ha - hb) < 4)
      continue;
    for (int k = 0; k < n; k++) {
      int i = (rp->y0 + k) * gw + rp->x;
      g_grid_top[i] = (int16)(ha + (hb - ha) * k / n);
      g_grid_bot[i] = (int16)(ha + (hb - ha) * (k + 1) / n);
      g_grid_shift[i] = INT16_MIN;  // shift equals height on faces
    }
  }
  for (int j = 0; j < g_th; j++) {
    for (int i = 0; i < g_tw; i++) {
      int gi = j * gw + i;
      int16 *o = &g_height[gi * 4];
      int16 st = g_grid_shift[gi] == INT16_MIN ? g_grid_top[gi] : g_grid_shift[gi];
      int16 sb = g_grid_shift[gi] == INT16_MIN ? g_grid_bot[gi] : g_grid_shift_bot[gi];
      float lift = Lift();
      o[0] = (int16)lroundf(g_grid_top[gi] * lift), o[1] = (int16)lroundf(g_grid_bot[gi] * lift);
      o[2] = (int16)lroundf(st * lift), o[3] = (int16)lroundf(sb * lift);
    }
  }
}

// ---- small matrix helpers (column-major, like GL) ----
static void MatMul(float *r, const float *a, const float *b) {
  float t[16];
  for (int c = 0; c < 4; c++)
    for (int rr = 0; rr < 4; rr++)
      t[c * 4 + rr] = a[0 * 4 + rr] * b[c * 4 + 0] + a[1 * 4 + rr] * b[c * 4 + 1] +
                      a[2 * 4 + rr] * b[c * 4 + 2] + a[3 * 4 + rr] * b[c * 4 + 3];
  memcpy(r, t, sizeof(t));
}

typedef struct Camera {
  float mvp[16], eye[3], up[3], near_z, far_z;
} Camera;

static float g_tilt, g_tilt_goal;  // radians away from straight down; g_tilt eases to the goal
static const float kBackground[3] = { 0.04f, 0.04f, 0.07f };

static void SetupCamera(Camera *cam, float aspect) {
  const float f = 15.0f * 3.14159265f / 180.0f;  // half vertical fov
  float t = g_tilt * Lift(), H = (float)g_h;
  // Pick distance and target so the top and bottom screen edges hit the map edges exactly.
  float d = H / (cosf(t) * (tanf(t + f) - tanf(t - f)));
  float c = H * 0.5f - d * (sinf(t) - cosf(t) * tanf(t - f));
  float dir[3] = { 0, cosf(t), sinf(t) };  // from target to eye
  for (int i = 0; i < 3; i++) cam->eye[i] = (i == 2 ? c : 0) + d * dir[i];
  cam->eye[1] += g_cam_level * Lift(), cam->eye[2] += g_cam_level * Lift();  // a level L is at height L, shifted L
  cam->up[0] = 0, cam->up[1] = sinf(t), cam->up[2] = -cosf(t);
  cam->near_z = d * 0.25f, cam->far_z = d * 3.0f;
  // view = rows (right, up, back) with back = dir
  float right[3] = { 1, 0, 0 };
  float view[16] = {
    right[0], cam->up[0], dir[0], 0,
    right[1], cam->up[1], dir[1], 0,
    right[2], cam->up[2], dir[2], 0,
    0, 0, 0, 1 };
  for (int i = 0; i < 3; i++) {
    float *axis = i == 0 ? right : i == 1 ? cam->up : dir;
    view[12 + i] = -(axis[0] * cam->eye[0] + axis[1] * cam->eye[1] + axis[2] * cam->eye[2]);
  }
  float n = cam->near_z, fz = cam->far_z, cot = 1.0f / tanf(f);
  // Horizontal scale: the middle row keeps the flat picture's width, so the near rows lose
  // little at the sides; the far corners show terrain past the screen edge (kExtend).
  float sx = cot / aspect * (2 * d * tanf(f) / H);
  float proj[16] = {
    sx, 0, 0, 0,
    0, cot, 0, 0,
    0, 0, (fz + n) / (n - fz), -1,
    0, 0, 2 * fz * n / (n - fz), 0 };
  MatMul(cam->mvp, proj, view);
}

// ---- shaders ----
static GLuint Compile(const char *vs_code, const char *fs_code) {
  GLuint p = glCreateProgram();
  const char *codes[2] = { vs_code, fs_code };
  char log[1024];
  int ok;
  for (int i = 0; i < 2; i++) {
    GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
    glShaderSource(s, 1, &codes[i], NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      Die(log);
    }
    glAttachShader(p, s);
  }
  glLinkProgram(p);
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    glGetProgramInfoLog(p, sizeof(log), NULL, log);
    Die(log);
  }
  return p;
}

static const char kTerrainVs[] = CODE(
  layout(location = 0) in vec2 aCorner;
  uniform mat4 uMvp;
  uniform isampler2D uHeight;
  uniform vec2 uFrac, uScreen;
  out vec2 vUv;
  out vec3 vPos;
  void main() {
    vec2 pixel = min(aCorner, uScreen + EXTEND - 1.0);
    ivec2 tile = ivec2(floor((pixel + uFrac) / 8.0));
    vec4 hv = vec4(texelFetch(uHeight, tile + MARGIN, 0));  // height top/bottom, shift top/bottom
    float fy = (pixel.y + uFrac.y) / 8.0 - float(tile.y);
    vPos = vec3(aCorner.x - uScreen.x * 0.5, mix(hv.x, hv.y, fy), aCorner.y - uScreen.y * 0.5 + mix(hv.z, hv.w, fy));
    vUv = aCorner / uScreen;
    gl_Position = uMvp * vec4(vPos, 1.0);
  }
);

static const char kTerrainFs[] = "#version 330 core\n" LIGHTS_GLSL GLSL(
  in vec2 vUv;
  in vec3 vPos;
  uniform sampler2D uColor, uFull;
  uniform usampler2D uLayer, uAttr;
  uniform vec2 uFrac, uScreen, uScroll;
  uniform float uAmbient, uTime;
  uniform int uNumBlobs;
  uniform float uBlobStrength;
  uniform vec4 uBlobs[32];  // ground ellipses: center x, z, radius x, z
  out vec4 FragColor;
  void main() {
    // Past the screen edge: mirror the picture, and fade into the background over the outer half.
    vec2 outside = max(-vUv, vUv - 1.0) * vec2(textureSize(uColor, 0));
    float fog = smoothstep(0.5, 1.0, max(outside.x, outside.y) / EXTEND);
    vec2 mv = 1.0 - abs(1.0 - abs(vUv));
    vec3 n = normalize(cross(dFdx(vPos), dFdy(vPos)));  // faces the camera
    vec3 L = normalize(vec3(-0.4, 1.0, 0.6));
    float shade = clamp(dot(n, L) / L.y, 0.0, 1.2);
    vec3 light = mix(uAmbient, 1.0, shade) + PointLights(vPos, n);
    // The game's own shadows lie on the ground: take those pixels from the full frame.
    ivec2 size = textureSize(uLayer, 0);
    bool shadow = texelFetch(uLayer, clamp(ivec2(mv * vec2(size)), ivec2(0), size - 1), 0).r == 7u;
    // Water (deep 0x08, shallow 0x09): sub-pixel refraction wobble and drifting glints,
    // anchored to world pixels so they don't slide when the camera scrolls.
    vec2 pixel = vUv * uScreen, uv = mv;
    ivec2 tile = clamp(ivec2(floor((pixel + uFrac) / 8.0)) + MARGIN, ivec2(0), textureSize(uAttr, 0) - 1);
    uint attr = texelFetch(uAttr, tile, 0).r;
    float glint = 0.0;
    if (!shadow && (attr == 8u || attr == 9u)) {
      vec2 w = pixel + uScroll;
      uv += vec2(sin(w.y * 0.35 + uTime * 2.0), sin(w.x * 0.3 + uTime * 1.6)) * 0.6 / uScreen;
      float c = sin(w.x * 0.21 + w.y * 0.13 + uTime * 1.3) * sin(w.y * 0.27 - w.x * 0.11 - uTime * 1.1)
              + 0.5 * sin(w.x * 0.07 - w.y * 0.19 + uTime * 0.7);  // third wave breaks up the lattice
      glint = pow(max(c / 1.5, 0.0), 4.0) * (attr == 8u ? 0.35 : 0.2);
    }
    vec3 tex = shadow ? texture(uFull, mv).rgb : texture(uColor, uv).rgb;
    for (int i = 0; i < uNumBlobs; i++) {
      vec2 d = (vPos.xz - uBlobs[i].xy) / uBlobs[i].zw;
      light *= 1.0 - uBlobStrength * smoothstep(1.0, 0.3, length(d));
    }
    FragColor = vec4(mix((tex + glint * vec3(0.9, 0.95, 1.0)) * light, BACKGROUND, fog), 1.0);
  }
);

static const char kSpriteVs[] = CODE(
  layout(location = 0) in vec3 aPos;
  layout(location = 1) in vec2 aUv;
  uniform mat4 uMvp;
  out vec2 vUv;
  out vec3 vPos;
  void main() {
    vUv = aUv;
    vPos = aPos;
    gl_Position = uMvp * vec4(aPos, 1.0);
  }
);

// Sprites: show only pixels whose winning layer is uLayerId.
static const char kMaskedFs[] = "#version 330 core\n" LIGHTS_GLSL GLSL(
  in vec2 vUv;
  in vec3 vPos;
  uniform sampler2D uColor;
  uniform usampler2D uLayer;
  uniform uint uLayerId;
  out vec4 FragColor;
  void main() {
    ivec2 p = ivec2(vUv * vec2(textureSize(uLayer, 0)));
    if (texelFetch(uLayer, p, 0).r != uLayerId)
      discard;
    vec3 light = vec3(1.0);
    if (uNumLights > 0)
      light += PointLights(vPos, normalize(cross(dFdx(vPos), dFdy(vPos))));
    FragColor = vec4(texture(uColor, vUv).rgb * light, 1.0);
  }
);

static const char kFullscreenVs[] = CODE(
  layout(location = 0) in vec2 aPos;
  out vec2 vUv;
  void main() {
    vUv = vec2(aPos.x * 0.5 + 0.5, 0.5 - aPos.y * 0.5);  // game textures are top-down
    gl_Position = vec4(aPos, 0.0, 1.0);
  }
);

// Depth of field focused at Link, bloom, warm grade, vignette.
static const char kPostFs[] = CODE(
  in vec2 vUv;
  uniform sampler2D uScene, uDepth;
  uniform sampler2D uFlat, uColor;  // flat frame now; game frame of the scene (may be older)
  uniform usampler2D uLayer;
  uniform float uNear, uFar, uFocus, uSharp, uFocusRange, uBlurMax;
  uniform float uEffects, uMix;  // post effects 0-1; 0 = the flat frame, 1 = the scene
  out vec4 FragColor;
  float Linear(vec2 uv) {
    float z = texture(uDepth, uv).r * 2.0 - 1.0;
    return 2.0 * uNear * uFar / (uFar + uNear - z * (uFar - uNear));
  }
  void main() {
    vec2 uv = vec2(vUv.x, 1.0 - vUv.y);  // FBO is bottom-up
    vec2 texel = 1.0 / vec2(textureSize(uScene, 0));
    float radius = uBlurMax * clamp((abs(Linear(uv) - uFocus) - uSharp) / uFocusRange, 0.0, 1.0);
    vec3 raw = texture(uScene, uv).rgb, col = raw, glow = vec3(0.0);
    for (int i = 0; i < 12; i++) {
      float a = float(i) * 2.39996;
      vec2 o = vec2(cos(a), sin(a)) * sqrt(float(i + 1) / 12.0);
      col += texture(uScene, uv + o * radius * texel).rgb;
      glow += max(texture(uScene, uv + o * 6.0 * texel).rgb - 0.75, 0.0);
    }
    col = col / 13.0 + glow / 12.0 * 0.9;
    col = pow(col, vec3(0.95)) * vec3(1.05, 1.0, 0.93);
    vec2 v = vUv - 0.5;
    col *= 1.0 - 0.6 * dot(v, v);
    col = mix(raw, clamp(col, 0.0, 1.0), smoothstep(0.0, 1.0, uEffects));
    // HUD and text (BG3) stay flat and unblurred.
    if (texelFetch(uLayer, ivec2(vUv * vec2(textureSize(uLayer, 0))), 0).r == HUD_LAYER)
      col = texture(uColor, vUv).rgb;
    col = mix(texture(uFlat, vUv).rgb, col, smoothstep(0.0, 1.0, uMix));
    FragColor = vec4(col, 1.0);
  }
);

static GLuint NewTexture() {
  GLuint t;
  glGenTextures(1, &t);
  glBindTexture(GL_TEXTURE_2D, t);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  return t;
}

static bool Init(SDL_Window *window) {
  if (!g_flat.Initialize(window))
    return false;
  g_window = window;
  g_tilt = g_tilt_goal = IntMin(g_config.tilt_25d ? g_config.tilt_25d : 35, 60) * 3.14159265f / 180.0f;
  InitHeightTable();
  static const uint16 kShadowChars[] = { 0x28, 0x38, 0x6c, 0x6e, 0x7e };
  for (size_t i = 0; i < countof(kShadowChars); i++)
    g_obj_tags[kShadowChars[i]] = 1;
  char vs[sizeof(kTerrainVs) + 64], fs[sizeof(kTerrainFs) + 160];
  snprintf(vs, sizeof(vs), "#version 330 core\n#define MARGIN %d\n#define EXTEND %d.0\n%s",
           kMargin, kExtend, strchr(kTerrainVs, '\n') + 1);
  snprintf(fs, sizeof(fs), "#version 330 core\n#define MARGIN %d\n#define EXTEND %d.0\n#define BACKGROUND vec3(%f, %f, %f)\n%s",
           kMargin, kExtend, kBackground[0], kBackground[1], kBackground[2], strchr(kTerrainFs, '\n') + 1);
  g_prog_terrain = Compile(vs, fs);
  g_prog_sprite = Compile(kSpriteVs, kMaskedFs);
  char post[sizeof(kPostFs) + 64];
  snprintf(post, sizeof(post), "#version 330 core\n#define HUD_LAYER %du\n%s", kLayerBg3, strchr(kPostFs, '\n') + 1);
  g_prog_post = Compile(kFullscreenVs, post);
  g_tex_color = NewTexture();
  g_tex_bg = NewTexture();
  g_tex_layer = NewTexture();
  g_tex_height = NewTexture();
  g_tex_attr = NewTexture();
  g_tex_flat = NewTexture();
  g_fbo_color = NewTexture();
  g_fbo_depth = NewTexture();
  glGenFramebuffers(1, &g_fbo);

  static const float kQuad[] = { -1, 1, -1, -1, 1, 1, 1, -1 };
  GLuint vbo;
  glGenVertexArrays(1, &g_quad_vao);
  glBindVertexArray(g_quad_vao);
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
  glEnableVertexAttribArray(0);

  glGenVertexArrays(1, &g_sprite_vao);
  glBindVertexArray(g_sprite_vao);
  glGenBuffers(1, &g_sprite_vbo);
  glBindBuffer(GL_ARRAY_BUFFER, g_sprite_vbo);
  glBufferData(GL_ARRAY_BUFFER, kMaxQuads * 6 * 5 * sizeof(float), NULL, GL_DYNAMIC_DRAW);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), 0);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)(3 * sizeof(float)));
  glEnableVertexAttribArray(0);
  glEnableVertexAttribArray(1);
  glBindVertexArray(0);
  return true;
}

static void Destroy() {
  g_flat.Destroy();
}

// One vertex per pixel corner, so height steps are at most one pixel wide.
static void BuildMesh() {
  int mw = g_w + 2 * kExtend, mh = g_h + 2 * kExtend, vw = mw + 1, vh = mh + 1;
  float *v = malloc(vw * vh * 2 * sizeof(float));
  uint32 *idx = malloc(mw * mh * 6 * sizeof(uint32)), *ip = idx;
  for (int y = 0; y < vh; y++)
    for (int x = 0; x < vw; x++)
      v[(y * vw + x) * 2] = (float)(x - kExtend), v[(y * vw + x) * 2 + 1] = (float)(y - kExtend);
  for (int y = 0; y < mh; y++)
    for (int x = 0; x < mw; x++) {
      uint32 a = y * vw + x, b = a + 1, c = a + vw, d = c + 1;
      *ip++ = a, *ip++ = c, *ip++ = b, *ip++ = b, *ip++ = c, *ip++ = d;
    }
  if (!g_mesh_vao) {
    glGenVertexArrays(1, &g_mesh_vao);
    glGenBuffers(1, &g_mesh_vbo);
    glGenBuffers(1, &g_mesh_ibo);
  }
  glBindVertexArray(g_mesh_vao);
  glBindBuffer(GL_ARRAY_BUFFER, g_mesh_vbo);
  glBufferData(GL_ARRAY_BUFFER, vw * vh * 2 * sizeof(float), v, GL_STATIC_DRAW);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_mesh_ibo);
  glBufferData(GL_ELEMENT_ARRAY_BUFFER, (ip - idx) * sizeof(uint32), idx, GL_STATIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
  glEnableVertexAttribArray(0);
  glBindVertexArray(0);
  g_mesh_count = (GLuint)(ip - idx);
  free(v);
  free(idx);
}

static void BeginDraw(int width, int height, uint8 **pixels, int *pitch) {
  g_flat.BeginDraw(width, height, pixels, pitch);
  g_pixels = *pixels;
  g_w = width, g_h = height;
  Ppu *ppu = g_zenv.ppu;
  uint8 module = main_module_index;
  // Turned off with the toggle key, keep drawing 2.5D while it eases back to flat.
  g_use_3d = (g_enabled || g_mix > 0) && (module == 7 || module == 9) && ppu->mode == 1 && !ppu->forcedBlank &&
             (ppu->renderFlags & kPpuRenderFlags_NewRenderer) && width == 256 + ppu->extraLeftRight * 2;
  if (!g_use_3d) {
    ppu->layerBuffer = ppu->bgOnlyBuffer = NULL;
    ppu->objCharTag = NULL;
    return;
  }
  if (width != g_alloc_w || height != g_alloc_h) {
    g_alloc_w = width, g_alloc_h = height;
    g_tw = width / 8 + 2 + 2 * kMargin, g_th = height / 8 + 2 + 2 * kMargin;
    free(g_bg_only), free(g_layer), free(g_height);
    g_bg_only = malloc(width * height * 4);
    g_layer = malloc(width * height);
    g_height = malloc(g_tw * g_th * 4 * sizeof(int16));
    BuildMesh();
  }
  memset(g_bg_only, 0, width * height * 4);
  memset(g_layer, 5, width * height);  // lines the PPU skips count as backdrop
  ppu->layerBuffer = g_layer;
  ppu->bgOnlyBuffer = g_bg_only;
  ppu->objCharTag = g_obj_tags;
  BuildHeightMap();
}

static void Upload(GLuint tex, GLint ifmt, int w, int h, GLenum fmt, GLenum type, const void *data) {
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, data);
}

static void Bind(GLuint prog, const char *name, int unit, GLuint tex) {
  glActiveTexture(GL_TEXTURE0 + unit);
  glBindTexture(GL_TEXTURE_2D, tex);
  glUniform1i(glGetUniformLocation(prog, name), unit);
}

// Height and 3/4-view shift of the ground at a screen pixel (may be off screen, within the margin).
static void GroundAt(int sx, int sy, float *height, float *shift) {
  int tx = IntMin(IntMax((int)floorf((sx + g_frac_x) / 8) + kMargin, 0), g_tw - 1);
  int ty = IntMin(IntMax((int)floorf((sy + g_frac_y) / 8) + kMargin, 0), g_th - 1);
  const int16 *hv = &g_height[(ty * g_tw + tx) * 4];
  *height = hv[1], *shift = hv[3];
}

typedef struct Rect { int x0, y0, x1, y1; } Rect;

// Group OAM entries that touch into one rect per character, so e.g. Link's head and body
// stand up together, anchored at their common bottom edge.
static int CollectSpriteRects(Rect *out) {
  Ppu *ppu = g_zenv.ppu;
  static const uint8 kSizes[8][2] = { {8, 16}, {8, 32}, {8, 64}, {16, 32}, {16, 64}, {32, 64}, {16, 32}, {16, 32} };
  int n = 0, e = ppu->extraLeftRight;
  for (int i = 0; i < 128; i++) {
    int y = ppu->oam[i * 2] >> 8;
    if (y == 0xf0 || g_obj_tags[ppu->oam[i * 2 + 1] & 0x1ff])
      continue;  // hidden, or a shadow (drawn on the ground)
    int high = ppu->oam[0x100 + (i >> 3)] >> ((i & 7) * 2);
    int size = kSizes[ppu->objSize][(high >> 1) & 1];
    int x = (ppu->oam[i * 2] & 0xff) + (high & 1) * 256;
    x -= (x >= 256 + e) * 512;
    if (y >= 0xe0) y -= 256;
    Rect r = { x + e, y + 1, x + e + size, y + 1 + size };
    if (r.x1 <= 0 || r.x0 >= g_w || r.y1 <= 0 || r.y0 >= g_h)
      continue;
    out[n++] = r;
  }
  // ponytail: O(n^2) merge, n <= 128 per frame.
  for (bool merged = true; merged;) {
    merged = false;
    for (int a = 0; a < n; a++)
      for (int b = a + 1; b < n; b++) {
        Rect *p = &out[a], *q = &out[b];
        if (p->x0 <= q->x1 && q->x0 <= p->x1 && p->y0 <= q->y1 && q->y0 <= p->y1) {
          p->x0 = IntMin(p->x0, q->x0), p->y0 = IntMin(p->y0, q->y0);
          p->x1 = IntMax(p->x1, q->x1), p->y1 = IntMax(p->y1, q->y1);
          out[b--] = out[--n];
          merged = true;
        }
      }
  }
  return n;
}

typedef struct Lights { int n; float pos[kMaxLights * 4], color[kMaxLights * 3]; } Lights;

static void AddLight(Lights *l, int wx, int wy, float lift, float r, float g, float b, float radius) {
  if (l->n == kMaxLights)
    return;
  int sx = (int16)(wx - BG2HOFS_copy) + g_zenv.ppu->extraLeftRight, sy = (int16)(wy - BG2VOFS_copy);
  if (sx < -radius || sx > g_w + radius || sy < -radius || sy > g_h + radius)
    return;
  float height, shift, flicker = 0.85f + 0.15f * sinf(frame_counter * 0.35f + l->n * 1.7f);
  GroundAt(sx, sy, &height, &shift);
  float *p = &l->pos[l->n * 4], *c = &l->color[l->n * 3];
  p[0] = sx - g_w * 0.5f, p[1] = height + lift, p[2] = sy - g_h * 0.5f + shift, p[3] = radius;
  c[0] = r * flicker, c[1] = g * flicker, c[2] = b * flicker;
  l->n++;
}

// Wall torches are part of the room's background art; find them in its object list. Objects are
// 3 bytes; each layer ends with 0xffff, and a layer can switch to door entries at 0xfff0.
static void AddWallTorches(Lights *l) {
  const uint8 *p = GetDungeonRoomLayout(dungeon_room_index);
  int ox = (dungeon_room_index & 15) * 512, oy = (dungeon_room_index >> 4 & 15) * 512, i = 2;
  for (int layer = 0; layer < 3; layer++) {
    for (;;) {
      uint16 d = WORD(p[i]);
      if (d == 0xffff)
        break;
      if (d == 0xfff0) {  // doors until the end of the layer
        for (i += 2; WORD(p[i]) != 0xffff; i += 2) {}
        break;
      }
      uint8 type = p[i + 2];
      i += 3;
      if ((d & 0xfc) == 0xfc || type >= 0xf8)
        continue;  // other object subtypes
      int x = (uint8)d >> 2, y = d >> 10, count = ((d & 3) << 2 | (d >> 8 & 3)) + 1;
      bool north = type == 0x55 || type == 0x56, west = type == 0x7f || type == 0x80;
      for (int k = 0; (north || west) && k < count; k++)  // north: 4x2 tiles, west: 2x4, 12 tiles apart
        AddLight(l, ox + (x + (north ? 2 + 12 * k : 1)) * 8, oy + (y + (north ? 1 : 2 + 12 * k)) * 8, 16, 0.8f, 0.45f, 0.15f, 96);
    }
    i += 2;
  }
}

static void CollectLights(Lights *l) {
  l->n = 0;
  if (player_is_indoors) {
    // Lit torches of the current room; the tilemap wraps every 512 pixels.
    for (int i = dung_index_of_torches_start; i < dung_index_of_torches; i += 2) {
      uint16 t = dung_object_tilemap_pos[i >> 1];
      if (!(t & 0x8000))
        continue;
      int tile = (t >> 1) & 0xfff;
      int wx = (BG2HOFS_copy & ~0x1ff) + (tile & 63) * 8 + 8, wy = (BG2VOFS_copy & ~0x1ff) + (tile >> 6) * 8 + 8;
      if (wx < BG2HOFS_copy - 128) wx += 512;
      if (wy < BG2VOFS_copy - 128) wy += 512;
      AddLight(l, wx, wy, 14, 0.8f, 0.45f, 0.15f, 96);
    }
    AddWallTorches(l);
    if (dung_want_lights_out && link_item_torch)  // the lamp lights up dark rooms around Link
      AddLight(l, link_x_coord + 8, link_y_coord + 12, 20, 0.5f, 0.4f, 0.25f, 80);
  }
  for (int k = 0; k < 16; k++) {  // enemy fire and sparks
    if (!sprite_state[k])
      continue;
    int type = sprite_type[k], wx = sprite_x_lo[k] | sprite_x_hi[k] << 8, wy = sprite_y_lo[k] | sprite_y_hi[k] << 8;
    if (type == 0x70 || type == 0x80 || type == 0x87)  // King Helmasaur fireball, fire snake, Kodongo fire
      AddLight(l, wx + 8, wy + 8, 8, 1.0f, 0.5f, 0.15f, 64);
    else if (type == 0x7e || type == 0x7f)  // firebars: light at the pivot, reaching along the bar
      AddLight(l, wx + 8, wy + 8, 8, 1.0f, 0.5f, 0.15f, 112);
    else if (type == 0x5b || type == 0x5c)  // sparks
      AddLight(l, wx + 8, wy + 8, 6, 0.4f, 0.6f, 1.0f, 48);
  }
  for (int k = 0; k < 10; k++) {
    int type = ancilla_type[k], wx = ancilla_x_lo[k] | ancilla_x_hi[k] << 8, wy = ancilla_y_lo[k] | ancilla_y_hi[k] << 8;
    if (type == 0x02 || type == 0x2f || type == 0x32 || type == 0x34)  // fire rod, lamp flame, fireballs, fire
      AddLight(l, wx + 8, wy + 8, 8, 1.0f, 0.5f, 0.15f, 72);
    else if (type == 0x33 || type == 0x3a)  // explosions
      AddLight(l, wx + 8, wy + 8, 12, 1.5f, 0.9f, 0.4f, 128);
  }
}

static void SetLights(GLuint prog, const Lights *l) {
  glUniform1i(glGetUniformLocation(prog, "uNumLights"), l->n);
  glUniform4fv(glGetUniformLocation(prog, "uLightPos"), kMaxLights, l->pos);
  float color[countof(l->color)];  // lights grow in with the tilt
  for (size_t i = 0; i < countof(color); i++)
    color[i] = l->color[i] * Lift();
  glUniform3fv(glGetUniformLocation(prog, "uLightColor"), kMaxLights, color);
}

// Soft contact shadow on the ground under each standing character (the game's own shadow is
// mostly hidden under the character's feet).
// Each falls a little away from the sun, or from the nearest point light within its reach,
// and stretches that way.
static void SetBlobShadows(GLuint prog, const Rect *rects, int n, const Lights *lights) {
  float blobs[kMaxBlobs * 4];
  int nb = 0;
  for (int i = 0; i < n && nb < kMaxBlobs; i++) {
    const Rect *r = &rects[i];
    float w = fminf((float)(r->x1 - r->x0), 48), ground, shift;  // merged groups and bosses: capped
    GroundAt((r->x0 + r->x1) / 2, r->y1 - 1, &ground, &shift);
    float *b = &blobs[nb++ * 4];
    b[0] = (r->x0 + r->x1) * 0.5f - g_w * 0.5f, b[1] = r->y1 - 2 - g_h * 0.5f + shift;
    float ox = 1.7f, oz = -2.5f;  // away from the sun (the terrain shader's light comes from -x, +z)
    for (int k = 0; k < lights->n; k++) {
      const float *lp = &lights->pos[k * 4];
      float dx = b[0] - lp[0], dz = b[1] - lp[2], d = sqrtf(dx * dx + dz * dz), s = 1 - d / lp[3];
      if (s > 0 && d > 1)
        ox = ox * (1 - s) + dx / d * 6 * s, oz = oz * (1 - s) + dz / d * 6 * s;
    }
    // Shift and stretch along the same direction, so the shadow reaches away from the light.
    b[0] += ox * Lift(), b[1] += oz * Lift();
    b[2] = w * 0.45f + fabsf(ox) * Lift(), b[3] = w * 0.2f + fabsf(oz) * Lift();
  }
  glUniform1i(glGetUniformLocation(prog, "uNumBlobs"), nb);
  glUniform1f(glGetUniformLocation(prog, "uBlobStrength"), 0.4f * Lift());
  glUniform4fv(glGetUniformLocation(prog, "uBlobs"), kMaxBlobs, blobs);
}

static void DrawSprites(Camera *cam, const Lights *lights, const Rect *rects, int n) {
  static float verts[kMaxQuads * 6 * 5];
  float *v = verts;
  for (int i = 0; i < n; i++) {
    Rect r = rects[i];
    int fx = IntMin(IntMax((r.x0 + r.x1) / 2, 0), g_w - 1), fy = IntMin(IntMax(r.y1 - 1, 0), g_h - 1);
    float ground, shift;
    GroundAt(fx, fy, &ground, &shift);
    float bz = r.y1 - g_h * 0.5f + shift;
    // corners: (x, distance above the bottom edge)
    float cx[4] = { (float)r.x0, (float)r.x1, (float)r.x0, (float)r.x1 };
    float cy[4] = { (float)(r.y1 - r.y0), (float)(r.y1 - r.y0), 0, 0 };
    static const int kOrder[6] = { 0, 2, 1, 1, 2, 3 };
    for (int k = 0; k < 6; k++) {
      int c = kOrder[k];
      // lean the sprite to face the camera: offset along the camera's up vector
      *v++ = cx[c] - g_w * 0.5f;
      *v++ = ground + cy[c] * cam->up[1];
      *v++ = bz + cy[c] * cam->up[2];
      *v++ = cx[c] / g_w;
      *v++ = (r.y1 - cy[c]) / g_h;
    }
  }
  if (!n)
    return;
  glUseProgram(g_prog_sprite);
  SetLights(g_prog_sprite, lights);
  glUniformMatrix4fv(glGetUniformLocation(g_prog_sprite, "uMvp"), 1, GL_FALSE, cam->mvp);
  Bind(g_prog_sprite, "uColor", 0, g_tex_color);
  Bind(g_prog_sprite, "uLayer", 1, g_tex_layer);
  glUniform1ui(glGetUniformLocation(g_prog_sprite, "uLayerId"), kLayerObj);
  glBindVertexArray(g_sprite_vao);
  glBindBuffer(GL_ARRAY_BUFFER, g_sprite_vbo);
  glBufferSubData(GL_ARRAY_BUFFER, 0, (v - verts) * sizeof(float), verts);
  // The PPU already resolved what hides each sprite, so draw on top, but write depth for focus blur.
  glDepthFunc(GL_ALWAYS);
  glDrawArrays(GL_TRIANGLES, 0, n * 6);
  glDepthFunc(GL_LESS);
}

static void EndDraw() {
  // 1/3 s. Leaving 2.5D for a screen it can't draw (menus, blanking) crossfades from the last scene.
  g_mix = g_use_3d && g_enabled ? fminf(g_mix + 1 / 20.0f, 1) : fmaxf(g_mix - 1 / 20.0f, 0);
  // A black screen has nothing to animate: arrive through stairs, doors and warps already tilted.
  if (g_zenv.ppu->forcedBlank || g_zenv.ppu->brightness == 0)
    g_mix = g_use_3d && g_enabled ? 1.0f : 0.0f;
  g_tilt += (g_tilt_goal - g_tilt) * 0.15f;
  if (!g_use_3d && (g_mix == 0 || !g_fbo_w)) {
    g_flat.EndDraw();
    return;
  }
  int dw, dh;
  SDL_GL_GetDrawableSize(g_window, &dw, &dh);
  int vw = dw, vh = dh;
  if (!g_config.ignore_aspect_ratio) {
    if (vw * g_h < vh * g_w)
      vh = vw * g_h / g_w;
    else
      vw = vh * g_w / g_h;
  }
  int vx = (dw - vw) >> 1, vy = (dh - vh) >> 1;

  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  // Leaving 2.5D there is no new scene: fade from the last one, whose textures and post uniforms
  // stay as they were. The live frame goes to its own texture.
  GLuint flat = g_use_3d ? g_tex_color : g_tex_flat;
  Upload(flat, GL_RGBA, g_w, g_h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_pixels);
  if (g_use_3d) {
    Upload(g_tex_bg, GL_RGBA, g_w, g_h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_bg_only);
    Upload(g_tex_layer, GL_R8UI, g_w, g_h, GL_RED_INTEGER, GL_UNSIGNED_BYTE, g_layer);
    Upload(g_tex_height, GL_RGBA16I, g_tw, g_th, GL_RGBA_INTEGER, GL_SHORT, g_height);
    Upload(g_tex_attr, GL_R8UI, g_tw, g_th, GL_RED_INTEGER, GL_UNSIGNED_BYTE, g_grid_attr);

    if (vw != g_fbo_w || vh != g_fbo_h) {
      g_fbo_w = vw, g_fbo_h = vh;
      Upload(g_fbo_color, GL_RGBA8, vw, vh, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      Upload(g_fbo_depth, GL_DEPTH_COMPONENT24, vw, vh, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
      glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fbo_color, 0);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, g_fbo_depth, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Die("2.5D framebuffer incomplete");
    }

    Camera cam;
    SetupCamera(&cam, (float)g_w / g_h);

    // Scene into the FBO.
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, vw, vh);
    glClearColor(kBackground[0], kBackground[1], kBackground[2], 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glUseProgram(g_prog_terrain);
    glUniformMatrix4fv(glGetUniformLocation(g_prog_terrain, "uMvp"), 1, GL_FALSE, cam.mvp);
    glUniform2f(glGetUniformLocation(g_prog_terrain, "uFrac"), g_frac_x, g_frac_y);
    glUniform2f(glGetUniformLocation(g_prog_terrain, "uScreen"), (float)g_w, (float)g_h);
    static uint32 frames;
    glUniform2f(glGetUniformLocation(g_prog_terrain, "uScroll"), (float)g_scroll_x, (float)g_scroll_y);
    glUniform1f(glGetUniformLocation(g_prog_terrain, "uTime"), (float)(frames++ / 60.0));
    glUniform1f(glGetUniformLocation(g_prog_terrain, "uAmbient"), player_is_indoors ? 0.55f : 0.7f);
    Bind(g_prog_terrain, "uColor", 0, g_tex_bg);
    Bind(g_prog_terrain, "uFull", 2, g_tex_color);
    Bind(g_prog_terrain, "uLayer", 3, g_tex_layer);
    Bind(g_prog_terrain, "uHeight", 1, g_tex_height);
    Bind(g_prog_terrain, "uAttr", 4, g_tex_attr);
    Lights lights;
    CollectLights(&lights);
    SetLights(g_prog_terrain, &lights);
    Rect rects[kMaxQuads];
    int nrects = CollectSpriteRects(rects);
    SetBlobShadows(g_prog_terrain, rects, nrects, &lights);
    glBindVertexArray(g_mesh_vao);
    glDrawElements(GL_TRIANGLES, g_mesh_count, GL_UNSIGNED_INT, 0);
    DrawSprites(&cam, &lights, rects, nrects);
    glDisable(GL_DEPTH_TEST);

    float lx = (int16)(link_x_coord - BG2HOFS_copy) + g_zenv.ppu->extraLeftRight + 8 - g_w * 0.5f;
    float lz = (int16)(link_y_coord - BG2VOFS_copy) + 16 - g_h * 0.5f + g_cam_level * Lift();
    float ly = cam.eye[1] - g_cam_level * Lift();
    float focus = sqrtf(lx * lx + ly * ly + (lz - cam.eye[2]) * (lz - cam.eye[2]));
    glUseProgram(g_prog_post);
    glUniform1f(glGetUniformLocation(g_prog_post, "uNear"), cam.near_z);
    glUniform1f(glGetUniformLocation(g_prog_post, "uFar"), cam.far_z);
    glUniform1f(glGetUniformLocation(g_prog_post, "uFocus"), focus);
    glUniform1f(glGetUniformLocation(g_prog_post, "uSharp"), g_h * 0.2f);  // sharp zone around Link
    glUniform1f(glGetUniformLocation(g_prog_post, "uFocusRange"), g_h * 0.6f);
    glUniform1f(glGetUniformLocation(g_prog_post, "uBlurMax"), 3.0f * IntMin(g_config.depth_of_field, 100) / 100 * vh / g_h);
  }

  // Post-process to the window.
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, dw, dh);
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  glViewport(vx, vy, vw, vh);
  glUseProgram(g_prog_post);
  // Drawing 2.5D, the scene itself starts out flat: only the post effects ease in. Otherwise
  // crossfade from the last scene to the flat frame.
  glUniform1f(glGetUniformLocation(g_prog_post, "uEffects"), g_use_3d ? g_mix : 1.0f);
  glUniform1f(glGetUniformLocation(g_prog_post, "uMix"), g_use_3d ? 1.0f : g_mix);
  Bind(g_prog_post, "uFlat", 2, flat);
  Bind(g_prog_post, "uColor", 3, g_tex_color);
  Bind(g_prog_post, "uLayer", 4, g_tex_layer);
  Bind(g_prog_post, "uScene", 0, g_fbo_color);
  Bind(g_prog_post, "uDepth", 1, g_fbo_depth);
  glBindVertexArray(g_quad_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

  glBindVertexArray(0);
  glActiveTexture(GL_TEXTURE0);
  SDL_GL_SwapWindow(g_window);
}

void OpenGL25DRenderer_Toggle() {
  g_enabled = !g_enabled;
}

// Steps the tilt through 15, 25, ... 55 degrees, wrapping around; the camera eases to it.
// Both settings are saved back to the config file.
void OpenGL25DRenderer_CycleTilt() {
  float deg = g_tilt_goal * 180.0f / 3.14159265f;
  int next = 15;
  while (next <= 55 && next <= deg + 0.5f)
    next += 10;
  next = next > 55 ? 15 : next;
  g_tilt_goal = next * 3.14159265f / 180.0f;
  g_config.tilt_25d = (uint8)next;
  SaveConfigValue("Tilt", next);
}

// Steps the depth-of-field blur through 0, 20, 40, 70, 100, wrapping around.
void OpenGL25DRenderer_CycleBlur() {
  static const uint8 kSteps[] = { 0, 20, 40, 70, 100 };
  size_t i = 0;
  while (i < countof(kSteps) && kSteps[i] <= g_config.depth_of_field)
    i++;
  g_config.depth_of_field = kSteps[i < countof(kSteps) ? i : 0];
  SaveConfigValue("DepthOfField", g_config.depth_of_field);
}

void OpenGL25DRenderer_Create(struct RendererFuncs *funcs) {
  OpenGLRenderer_Create(&g_flat, false);
  funcs->Initialize = &Init;
  funcs->Destroy = &Destroy;
  funcs->BeginDraw = &BeginDraw;
  funcs->EndDraw = &EndDraw;
}
