// Unit tests for the 2.5D height solver (src/opengl25d_height.c).
// Build and run with: make test
// Expected values follow the algorithm as it was moved out of src/opengl25d.c; a failure
// after a pure refactor means the refactor changed behaviour.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "src/opengl25d_height.h"

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

static HeightGrid g_grid;
static int16 g_out[kHeightGridMax * 4];

// Map characters to tile attributes: '.' floor, '#' wall, 'v' ledge dropping south,
// '^' ledge dropping north, 'o' pit, '~' deep water, ',' shallow water.
static void Fill(HeightGrid *g, const char *const *rows, int gh) {
  memset(g, 0, sizeof(*g));
  g->gw = (int)strlen(rows[0]), g->gh = gh;
  for (int y = 0; y < gh; y++)
    for (int x = 0; x < g->gw; x++) {
      char c = rows[y][x];
      g->attr[y * g->gw + x] = c == '#' ? 0x01 : c == 'v' ? 0x29 : c == '^' ? 0x28 : c == 'o' ? 0x20 : c == '~' ? 0x08 : c == ',' ? 0x09 : 0x00;
    }
}

static void Solve(int link_gx, int link_gy, float lift) {
  g_grid.link_gx = link_gx, g_grid.link_gy = link_gy;
  Height_Solve(&g_grid, lift, g_out);
}

// True if cell (x, y) holds {top, bottom, shift top, shift bottom}.
static bool H(int x, int y, int a, int b, int c, int d) {
  const int16 *o = &g_out[(y * g_grid.gw + x) * 4];
  if (o[0] == a && o[1] == b && o[2] == c && o[3] == d)
    return true;
  printf("  cell (%d,%d) = {%d,%d,%d,%d}, want {%d,%d,%d,%d}\n", x, y, o[0], o[1], o[2], o[3], a, b, c, d);
  return false;
}

static bool AllEqual(int v) {
  for (int i = 0; i < g_grid.gw * g_grid.gh * 4; i++)
    if (g_out[i] != v) {
      printf("  value %d of cell %d is %d, want %d\n", i % 4, i / 4, g_out[i], v);
      return false;
    }
  return true;
}

static const char *const kCliff[] = { "....", "....", "....", "....", "####", "####",
                                      "....", "....", "....", "....", "....", "...." };

static void test_flat(void) {
  static const char *const rows[] = { "........", "........", "........", "........",
                                      "........", "........", "........", "........" };
  Fill(&g_grid, rows, 8);
  Solve(4, 4, 1);
  CHECK(AllEqual(0));
}

static void test_cliff(void) {
  Fill(&g_grid, kCliff, 12);
  Solve(1, 9, 1);
  CHECK(H(1, 1, 16, 16, 16, 16));
  CHECK(H(1, 4, 16, 8, 16, 8));
  CHECK(H(1, 5, 8, 0, 8, 0));
  CHECK(H(1, 8, 0, 0, 0, 0));
}

static void test_cliff_lift(void) {
  Fill(&g_grid, kCliff, 12);
  Solve(1, 9, 0.5f);
  CHECK(H(1, 1, 8, 8, 8, 8));
}

static void test_ledge_south(void) {
  static const char *const rows[] = { "....", "....", "....", "....", "vvvv", "....", "....", "....", "....", "...." };
  Fill(&g_grid, rows, 10);
  Solve(1, 7, 1);
  CHECK(H(1, 1, 8, 8, 8, 8));
  CHECK(H(1, 4, 8, 0, 8, 0));
}

static void test_ledge_north(void) {
  static const char *const rows[] = { "....", "....", "....", "....", "^^^^", "....", "....", "....", "....", "...." };
  Fill(&g_grid, rows, 10);
  Solve(1, 7, 1);
  CHECK(H(1, 1, -8, -8, -8, -8));
  CHECK(H(1, 4, -8, 0, -8, 0));
}

static void test_single_wall_row(void) {
  static const char *const rows[] = { "....", "....", "....", "....", "####", "....", "....", "....", "....", "...." };
  Fill(&g_grid, rows, 10);
  Solve(1, 7, 1);
  CHECK(H(1, 4, 16, 16, 0, 0));
  CHECK(H(1, 1, 0, 0, 0, 0));
}

static void test_pit(void) {
  static const char *const rows[] = { "......", "......", "..o...", "......", "......", "......" };
  Fill(&g_grid, rows, 6);
  Solve(4, 4, 1);
  CHECK(H(2, 2, -24, -24, 0, 0));
}

static void test_rise_cap(void) {
  static const char *const rows[] = { "....", "....", "....", "....", "####", "####", "####", "####", "####",
                                      "....", "....", "....", "....", "....", "...." };
  Fill(&g_grid, rows, 15);
  Solve(1, 12, 1);
  CHECK(H(1, 1, 32, 32, 32, 32));  // 40 above Link, capped
}

static void test_pocket_and_drop_cap(void) {
  static const char *const rows[] = { ".....", ".....", ".....", ".....", ".....", ".....",
                                      "#####", "##.##", "#####", "#####", ".....", ".....", "....." };
  Fill(&g_grid, rows, 13);
  Solve(1, 1, 1);
  CHECK(H(1, 11, -24, -24, -24, -24));  // 32 below Link, capped
  bool same = true;  // the pocket inside the wall is part of the wall (test_pocket_in_wall)
  for (int y = 6; y < 10; y++)
    for (int k = 0; k < 4; k++)
      same &= g_out[(y * 5 + 2) * 4 + k] == g_out[(y * 5 + 1) * 4 + k];
  CHECK(same);
}

static const char *const kFloor4x12[] = { "....", "....", "....", "....", "....", "....",
                                          "....", "....", "....", "....", "....", "...." };

static void test_cache_keeps_levels(void) {
  Fill(&g_grid, kCliff, 12);
  Solve(1, 1, 1);
  CHECK(fabsf(Height_CameraLevel() - 2.4f) < 1e-4f);
  Fill(&g_grid, kFloor4x12, 12);
  g_grid.gy0 = 6;
  Solve(1, -5, 1);
  CHECK(AllEqual(0));  // ground seen before keeps its level, not the camera's (2)
}

static void test_cache_key_change(void) {
  Fill(&g_grid, kCliff, 12);
  Solve(1, 1, 1);
  Fill(&g_grid, kFloor4x12, 12);
  g_grid.gy0 = 6, g_grid.cache_key = 1;
  Solve(1, -5, 1);
  CHECK(AllEqual(2));
}

static void test_wall_at_grid_edge(void) {
  static const char *const rows[] = { "....", "....", "....", "....", "####", "####" };
  Fill(&g_grid, rows, 6);
  Solve(1, 1, 1);
  CHECK(H(1, 4, 16, 16, 0, 0));
  CHECK(H(1, 5, 16, 16, 0, 0));
}

// A wall line with deep water directly above and water below is a shoreline between two bands
// of water (the terraces of a lava crater), not a wall: it lies flat at the lower band's
// surface. A wall with ground on either side still stands, and so does one in shallow water or
// with shallow water above (a bush or post in a swamp, or on a pond's north bank).
static void test_wall_between_water(void) {
  static const char *const rows[] = { ".......", "#######", "~~~~~,,", "#######", "~~~,.,~", "......." };
  Fill(&g_grid, rows, 6);
  Solve(2, 0, 1);
  CHECK(H(2, 1, 16, 16, 0, 0));  // rim: ground above
  CHECK(H(2, 2, -6, -6, 0, 0));
  CHECK(H(2, 3, -6, -6, 0, 0));  // shoreline, deep water below
  CHECK(H(3, 3, -2, -2, 0, 0));  // shoreline, shallow water below
  CHECK(H(4, 3, 16, 16, 0, 0));  // ground below
  CHECK(H(5, 3, 16, 16, 0, 0));  // shallow water above and below
  CHECK(H(6, 3, 16, 16, 0, 0));  // shallow water above
}

// A one-tile gap in a wall (a dark brick the game marks as floor, as in the Desert Palace) is
// part of the wall: its column stands exactly like the columns beside it. So is one in the
// wall's bottom row, a notch with the floor below it (column 3).
static void test_pocket_in_wall(void) {
  static const char *const rows[] = { "......", "......", "######", "#.##.#", "###.##", "......", "......" };
  Fill(&g_grid, rows, 7);
  Solve(2, 6, 1);
  bool same = true;
  for (int y = 0; y < 7; y++)
    for (int k = 0; k < 4; k++)
      same &= g_out[(y * 6 + 1) * 4 + k] == g_out[(y * 6 + 2) * 4 + k] && g_out[(y * 6 + 4) * 4 + k] == g_out[(y * 6 + 2) * 4 + k] &&
              g_out[(y * 6 + 3) * 4 + k] == g_out[(y * 6 + 2) * 4 + k];
  CHECK(same);
}

// Indoors, a wall run much taller than any cliff is the void between two dungeon rooms (the
// grid's margin reaches into the next room). It is not a cliff face: it says nothing about the
// rooms' levels, and it stands flat at wall height. Ramping it, each column over a different
// span, covered the backdrop in thin side faces. Outdoors the same run is terrain and ramps.
static void test_void_between_rooms(void) {
  static const char *const rows[] = { "....", "....", "####", "####", "####", "####", "####", "####", "####",
                                      "####", "####", "####", "####", "##..", "....", "...." };
  Fill(&g_grid, rows, 16);
  g_grid.indoors = true;
  Solve(1, 15, 1);
  bool flat = true;
  for (int y = 2; y < 10; y++)
    for (int x = 0; x < 4; x++)
      flat &= g_out[(y * 4 + x) * 4] == 16 && g_out[(y * 4 + x) * 4 + 1] == 16;
  CHECK(flat);
  CHECK(H(1, 0, 0, 0, 0, 0));  // the next room is not raised by a cliff
  Height_Reset();
  Fill(&g_grid, rows, 16);
  Solve(1, 15, 1);
  CHECK(H(1, 0, 32, 32, 32, 32));  // outdoors: a cliff, as high as the cap allows
}

// A wall topped by a ledge, with the same level on both sides (the back wall of a dungeon room):
// no cliff ramps it, so it stands like any wall, its bottom row the painted face. Raised flat
// instead, its front edge became a 16 px face of one stretched pixel row: a black band.
static void test_ledge_topped_wall(void) {
  static const char *const rows[] = { "....", "....", "....", "....", ".^^^", ".###", ".###", "....", "....", "...." };
  Fill(&g_grid, rows, 10);
  Solve(2, 8, 1);
  CHECK(H(2, 6, 8, 0, 8, 0));  // painted face, standing up
  CHECK(H(2, 8, 0, 0, 0, 0));
}

// Widest screen: kPpuExtraLeftRight (96) on each side of 256 px, 240 lines; the renderer's grid
// is width / 8 + 2 + 2 * kMargin by height / 8 + 2 + 2 * kMargin.
enum { kWidestGw = (256 + 2 * 96) / 8 + 2 + 2 * 12, kTallestGh = 240 / 8 + 2 + 2 * 12 };

static void test_max_grid(void) {
  memset(&g_grid, 0, sizeof(g_grid));
  g_grid.gw = kWidestGw, g_grid.gh = kTallestGh;
  CHECK(g_grid.gw == 82 && g_grid.gh == 56);
  CHECK(g_grid.gw * g_grid.gh <= kHeightGridMax);
  Solve(41, 28, 1);
  CHECK(AllEqual(0));
}

// Busiest layout at that size: a floor row, then a two-row cliff, repeated. Every column has a
// cliff every three rows, more than the solver keeps (kMaxRuns ramps). The stripes are all the
// same size, so the top one anchors the group at level 0 and Link's, nine cliffs down, is far
// below: the camera snaps to it, and every level must stay within the caps around the camera
// (24 below, 32 above, plus 16 for a wall on top).
static void test_max_grid_striped(void) {
  memset(&g_grid, 0, sizeof(g_grid));
  g_grid.gw = kWidestGw, g_grid.gh = kTallestGh;
  for (int y = 0; y < g_grid.gh; y++)
    if (y % 3 != 0)
      memset(&g_grid.attr[y * g_grid.gw], 0x01, g_grid.gw);
  Solve(41, 27, 1);  // Link on the floor row in the middle
  int cam = (int)Height_CameraLevel();
  CHECK(cam == -144);
  bool in_range = true;
  for (int i = 0; i < g_grid.gw * g_grid.gh * 4; i++)
    in_range &= g_out[i] >= cam - 24 && g_out[i] <= cam + 32 + 16;
  CHECK(in_range);
  CHECK(H(41, 27, -144, -144, -144, -144));  // Link's floor is at the camera level
}

// A tile on screen last frame glides to new heights, a quarter of the way each frame; with the glide
// off (a skipped frame) it shows the new height at once.
static void test_glide(void) {
  static const char *const rows[] = { "....", "....", "....", "....", "....", "....",
                                      "....", "....", "....", "....", "....", "...." };
  Fill(&g_grid, rows, 12);
  Solve(1, 9, 1);
  Fill(&g_grid, kCliff, 12);
  g_grid.glide = 0.25f;
  Solve(1, 9, 1);
  CHECK(H(1, 1, 4, 4, 4, 4));
  Solve(1, 9, 1);
  CHECK(H(1, 1, 7, 7, 7, 7));
  g_grid.glide = 0;
  Solve(1, 9, 1);
  CHECK(H(1, 1, 16, 16, 16, 16));
}

int main(void) {
  static const struct { const char *name; void (*fn)(void); } kTests[] = {
#define T(f) { #f, f }
    T(test_flat), T(test_cliff), T(test_cliff_lift), T(test_ledge_south), T(test_ledge_north),
    T(test_single_wall_row), T(test_pit), T(test_rise_cap), T(test_pocket_and_drop_cap),
    T(test_cache_keeps_levels), T(test_cache_key_change), T(test_wall_at_grid_edge), T(test_wall_between_water), T(test_pocket_in_wall), T(test_void_between_rooms), T(test_ledge_topped_wall), T(test_max_grid), T(test_max_grid_striped), T(test_glide),
#undef T
  };
  int n = (int)(sizeof(kTests) / sizeof(kTests[0]));
  for (int i = 0; i < n; i++) {
    int before = g_failures;
    Height_Reset();
    kTests[i].fn();
    printf("%s %s\n", g_failures == before ? "PASS" : "FAIL", kTests[i].name);
  }
  printf("%d tests, %s\n", n, g_failures ? "FAILED" : "all passed");
  return g_failures != 0;
}
