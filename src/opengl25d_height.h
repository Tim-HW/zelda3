// Ground heights for the 2.5D renderer, solved from the game's tile attributes.
// Knows nothing about GL or game RAM: the renderer fills a HeightGrid and uploads the result.
#ifndef ZELDA3_OPENGL25D_HEIGHT_H_
#define ZELDA3_OPENGL25D_HEIGHT_H_

#include "types.h"

enum { kHeightGridMax = 96 * 64 };

typedef struct HeightGrid {
  int gw, gh;            // grid size in tiles
  int gx0, gy0;          // world tile of cell (0,0)
  int cache_key;         // coordinate space; a change forgets cached levels
  bool indoors;          // in a dungeon or house: tall wall runs are the void between rooms
  int link_gx, link_gy;  // Link's cell; may lie outside the grid
  float glide;           // 0: show solved heights at once; else the part of a change shown per frame
  uint8 attr[kHeightGridMax];  // tile attributes, row-major
} HeightGrid;

// out: gw*gh*4 int16 per cell: height top, height bottom, shift top, shift bottom (world px),
// each multiplied by lift (0 = flat, 1 = full 2.5D) and rounded.
void Height_Solve(const HeightGrid *g, float lift, int16 *out);
float Height_CameraLevel(void);  // eased ground level under Link
void Height_Reset(void);         // forget cached levels and the camera level

#endif  // ZELDA3_OPENGL25D_HEIGHT_H_
