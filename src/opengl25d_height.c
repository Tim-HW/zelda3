// Ground heights for the 2.5D renderer (see opengl25d_height.h). Moved out of opengl25d.c so
// it can be tested without GL or a running game: tests/test_height25d.c.
#include "opengl25d_height.h"
#include <math.h>
#include <string.h>

// Height offset in world pixels for each tile attribute (see TileDetect_ExecuteInner).
// Walls (16) and ledges are barriers between walkable regions; the rest is an offset from
// the region's ground level. This is the calibration knob: tune by eye.
static int8 g_attr_height[256];
static bool g_table_ready;

static void InitHeightTable() {
  static const uint8 kWall[] = { 0x01, 0x02, 0x03, 0x26, 0x27, 0x43,
    0x10, 0x11, 0x12, 0x13, 0x18, 0x19, 0x1a, 0x1b };  // solid and diagonal walls
  // Bushes, rocks and signs (0x50-0x57) stay flat: their art is round, and a raised square
  // block shows the grass of the tile's corners as pale faces around them.
  static const uint8 kLow[] = { 0x46,  // plaque
    0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d };  // chests
  for (size_t i = 0; i < countof(kWall); i++) g_attr_height[kWall[i]] = 16;
  for (size_t i = 0; i < countof(kLow); i++) g_attr_height[kLow[i]] = 8;
  g_attr_height[0x08] = -6;  // deep water
  g_attr_height[0x09] = -2;  // shallow water
  g_attr_height[0x20] = -24;  // pit
  for (int i = 0xb0; i <= 0xbd; i++) g_attr_height[i] = -24;
}

static bool IsLedge(uint8 a) { return a >= 0x28 && a <= 0x2f; }
static bool IsBarrier(uint8 a) { return g_attr_height[a] >= 16 || IsLedge(a); }
static bool IsWater(uint8 a) { return a == 0x08 || a == 0x09; }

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
// kMaxDrop/kMaxRise: levels are capped around Link; long chains of guesses add up otherwise.
// kMaxFace: indoors, a barrier run taller than this (in tiles) is the void between two rooms,
// not a cliff: it says nothing about levels and stands as a wall, not a ramp.
enum { kMaxDrop = 24, kMaxRise = 32, kMaxFace = 8, kMinRegion = 4, kGridMax = kHeightGridMax, kMaxEdges = 256, kMaxRuns = 1024, kRegionNone = -1 };

typedef struct LevelEdge { int16 a, b; int sum, n; } LevelEdge;  // level(a) - level(b) ~ sum / n
typedef struct Ramp { int16 x, y0, y1, a, b; } Ramp;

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

static int LabelRegions(const uint8 *attr, int gw, int gh) {
  int regions = 0;
  for (int i = 0; i < gw * gh; i++)
    g_grid_region[i] = kRegionNone;
  for (int i = 0; i < gw * gh; i++) {
    if (g_grid_region[i] != kRegionNone || IsBarrier(attr[i]))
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
        if (nb[k] >= 0 && g_grid_region[nb[k]] == kRegionNone && !IsBarrier(attr[nb[k]])) {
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
// What each world tile showed last frame (height top/bottom, shift top/bottom, before lift), and
// the frame it was shown in. A tile on screen in the previous frame glides to its new heights,
// so new information (a cliff coming into view, two areas linking up) never pops the ground.
static float g_shown[kCacheTiles * kCacheTiles][4];
static uint32 g_shown_frame[kCacheTiles * kCacheTiles], g_frame = 2;

static int16 *CachedLevel(int tx, int ty) {
  return &g_level_cache[(ty & (kCacheTiles - 1)) * kCacheTiles + (tx & (kCacheTiles - 1))];
}

// Breadth-first over the level edges gives each connected group its relative levels. The group
// is then placed where most of its tiles were seen before. A group never seen has its largest
// region (usually the main floor) placed at the camera's level, level with the ground Link is on.
// (Clamped so the levels can't creep towards the int16 limit over a long session.)
static void SolveLevels(int regions, int nedges, int gx0, int gy0, int gw, int gh) {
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
      int r = g_grid_region[y * gw + x], c = *CachedLevel(gx0 + x, gy0 + y);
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


void Height_Reset(void) {
  g_cache_key = -1;
  g_frame += 2;
  g_cam_level = 0;
}

float Height_CameraLevel(void) {
  return g_cam_level;
}

void Height_Solve(const HeightGrid *g, float lift, int16 *out) {
  if (!g_table_ready) {
    InitHeightTable();
    g_table_ready = true;
  }
  int gw = g->gw, gh = g->gh, gx0 = g->gx0, gy0 = g->gy0;
  // A tiny pocket with a wall directly above and below is a gap in the wall (a dark brick the
  // game marks as floor, as in the Desert Palace). Fill it in, or it splits the wall into short
  // runs that each stand up differently. So is a single tile with wall above, left and right: a
  // notch in the wall's bottom row.
  static uint8 g_fill_attr[kGridMax];
  memcpy(g_fill_attr, g->attr, gw * gh);
  const uint8 *attr = g_fill_attr;
  int regions = LabelRegions(attr, gw, gh), nedges = 0, nramps = 0;
  bool filled = false;
  for (int i = gw; i < gw * (gh - 1); i++) {
    int r = g_grid_region[i], x = i % gw;
    if (r == kRegionNone || !IsBarrier(g->attr[i - gw]))
      continue;
    bool pocket = g_region_size[r] < kMinRegion && IsBarrier(g->attr[i + gw]);
    bool notch = x > 0 && x < gw - 1 && IsBarrier(g->attr[i - 1]) && IsBarrier(g->attr[i + 1]);
    if (pocket || notch)
      g_fill_attr[i] = 0x01, filled = true;
  }
  if (filled)
    regions = LabelRegions(attr, gw, gh);
  for (int x = 0; x < gw; x++) {
    for (int y = 1; y < gh - 1; y++) {
      if (!IsBarrier(attr[y * gw + x]) || IsBarrier(attr[(y - 1) * gw + x]))
        continue;
      int y1 = y, ledge = 0;
      for (; y1 < gh - 1 && IsBarrier(attr[y1 * gw + x]); y1++)
        if (attr[y1 * gw + x] == 0x28 || attr[y1 * gw + x] == 0x29)
          ledge = attr[y1 * gw + x];
      int a = g_grid_region[(y - 1) * gw + x], b = g_grid_region[y1 * gw + x], n = y1 - y;
      // Tiny pockets between decorations say nothing reliable about levels.
      if (b != kRegionNone && a != b && g_region_size[a] >= kMinRegion && g_region_size[b] >= kMinRegion) {
        int d = ledge == 0x28 ? -8 * n : ledge == 0x29 || n >= 2 ? 8 * n : 0;
        if (d && (n <= kMaxFace || !g->indoors)) {
          AddEdge(&nedges, a, b, d);
          if (nramps < kMaxRuns)
            g_ramps[nramps++] = (Ramp){ (int16)x, (int16)y, (int16)(y1 - 1), (int16)a, (int16)b };
        }
      }
      y = y1;
    }
  }
  if (g->cache_key != g_cache_key) {
    g_cache_key = g->cache_key;
    g_frame += 2;  // nothing shown so far is in this coordinate space
    for (int i = 0; i < kCacheTiles * kCacheTiles; i++)
      g_level_cache[i] = INT16_MIN;
  }
  SolveLevels(regions, nedges, gx0, gy0, gw, gh);
  // Remember the solved levels; the caps and pocket fixes below are only for display.
  for (int y = 0; y < gh; y++)
    for (int x = 0; x < gw; x++)
      if (g_grid_region[y * gw + x] != kRegionNone)
        *CachedLevel(gx0 + x, gy0 + y) = g_region_level[g_grid_region[y * gw + x]];

  // Keep the ground Link stands on where the flat game would show it.
  int lx = g->link_gx, ly = g->link_gy;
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
      uint8 a = attr[i];
      if (!IsBarrier(a)) {
        base = g_region_level[g_grid_region[i]];
        h = base + g_attr_height[a];
      } else {
        for (int k = 1; k <= 6; k++) {
          int yy = y + k < gh ? y + k : -1, yu = y - k >= 0 ? y - k : -1;
          if (yy >= 0 && g_grid_region[yy * gw + x] != kRegionNone) { base = g_region_level[g_grid_region[yy * gw + x]]; break; }
          if (yu >= 0 && g_grid_region[yu * gw + x] != kRegionNone) { base = g_region_level[g_grid_region[yu * gw + x]]; break; }
        }
        h = base + (IsLedge(a) ? 8 : 16);
      }
      g_grid_top[i] = g_grid_bot[i] = (int16)h;
      g_grid_shift[i] = g_grid_shift_bot[i] = (int16)base;  // objects sit on the ground; only the ground level shifts
    }
  }
  // Walls and other obstacles: in the 3/4 view their lowest rows are the painted front face.
  // Stand those rows up (shift = height, like cliff faces) and put the rows above on top of them.
  // The top's shift grows from the ground behind to the face height, so it meets both without
  // a gap. Where a cliff joins two different levels, its ramp below overrides this; a run with a
  // ledge on top and the same level on both sides (a room's back wall) stands like any wall.
  // A run with deep water directly above and water below is the shore between two bands of
  // water (the terraces of a lava crater), not a wall: it lies flat at the lower band's surface.
  // With shallow water above it is a bush or post (in a swamp, on a pond's bank) and stands.
  for (int x = 0; x < gw; x++) {
    for (int y = 0; y < gh; y++) {
      if (!IsBarrier(attr[y * gw + x]) || (y > 0 && IsBarrier(attr[(y - 1) * gw + x])))
        continue;
      int y1 = y;
      bool ledge = false;
      for (; y1 < gh && IsBarrier(attr[y1 * gw + x]); y1++)
        ledge |= IsLedge(attr[y1 * gw + x]);
      int below = y1 < gh ? g_grid_region[y1 * gw + x] : kRegionNone, n = y1 - y;
      if (!ledge && y > 0 && attr[(y - 1) * gw + x] == 0x08 && y1 < gh && IsWater(attr[y1 * gw + x])) {
        int base = g_region_level[below], h = base + g_attr_height[attr[y1 * gw + x]];
        for (int k = y; k < y1; k++) {
          int i = k * gw + x;
          g_grid_top[i] = g_grid_bot[i] = (int16)h;
          g_grid_shift[i] = g_grid_shift_bot[i] = (int16)base;
        }
      } else if (below != kRegionNone && n >= 2) {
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
  g_frame++;
  for (int j = 0; j < gh; j++) {
    for (int i = 0; i < gw; i++) {
      int gi = j * gw + i;
      int16 *o = &out[gi * 4];
      int16 st = g_grid_shift[gi] == INT16_MIN ? g_grid_top[gi] : g_grid_shift[gi];
      int16 sb = g_grid_shift[gi] == INT16_MIN ? g_grid_bot[gi] : g_grid_shift_bot[gi];
      float t[4] = { g_grid_top[gi], g_grid_bot[gi], st, sb };
      int w = ((gy0 + j) & (kCacheTiles - 1)) * kCacheTiles + ((gx0 + i) & (kCacheTiles - 1));
      float *d = g_shown[w];
      bool seen = g->glide > 0 && g_shown_frame[w] == g_frame - 1;  // else new on screen: no glide
      for (int k = 0; k < 4; k++) {
        d[k] = seen ? d[k] + (t[k] - d[k]) * g->glide : t[k];
        if (fabsf(t[k] - d[k]) < 0.5f)
          d[k] = t[k];
        o[k] = (int16)lroundf(d[k] * lift);
      }
      g_shown_frame[w] = g_frame;
    }
  }
}
