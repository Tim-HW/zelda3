// 2.5D output method: draws the PPU's frame as a tilted, lit diorama.
// Terrain = the background without sprites, displaced by heights derived from the game's tile
// attributes. Sprites = upright quads facing the camera. BG3 (HUD/text) is drawn flat on top.
// Reads PPU state and game RAM only; never writes game state.
#include "third_party/gl_core/gl_core_3_1.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "types.h"
#include "util.h"
#include "config.h"
#include "zelda_rtl.h"
#include "variables.h"
#include "tile_detect.h"
#include "snes/ppu.h"

#define CODE(...) "#version 330 core\n" #__VA_ARGS__

void OpenGLRenderer_Create(struct RendererFuncs *funcs, bool use_opengl_es);

enum { kLayerBg3 = 2, kLayerObj = 4, kMaxQuads = 128 };

static struct RendererFuncs g_flat;
static SDL_Window *g_window;
static bool g_enabled = true, g_use_3d;
static uint8 *g_pixels, *g_bg_only, *g_layer, *g_height;
static int g_w, g_h, g_alloc_w, g_alloc_h, g_tw, g_th;
static float g_frac_x, g_frac_y;
static GLuint g_prog_terrain, g_prog_sprite, g_prog_overlay, g_prog_post;
static GLuint g_tex_color, g_tex_bg, g_tex_layer, g_tex_height;
static GLuint g_fbo, g_fbo_color, g_fbo_depth;
static int g_fbo_w, g_fbo_h;
static GLuint g_mesh_vao, g_mesh_vbo, g_mesh_ibo, g_mesh_count;
static GLuint g_quad_vao, g_sprite_vao, g_sprite_vbo;

// Height in world pixels for each tile attribute (see TileDetect_ExecuteInner).
// This is the calibration knob: tune by eye.
static int8 g_attr_height[256];

static void InitHeightTable() {
  static const uint8 kWall[] = { 0x01, 0x02, 0x03, 0x26, 0x27, 0x43,
    0x10, 0x11, 0x12, 0x13, 0x18, 0x19, 0x1a, 0x1b };  // solid and diagonal walls
  static const uint8 kLow[] = { 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,  // ledges
    0x46, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,  // plaque, liftables, rocks
    0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d };  // chests
  for (size_t i = 0; i < countof(kWall); i++) g_attr_height[kWall[i]] = 16;
  for (size_t i = 0; i < countof(kLow); i++) g_attr_height[kLow[i]] = 8;
  g_attr_height[0x08] = -6;  // deep water
  g_attr_height[0x09] = -2;  // shallow water
  g_attr_height[0x20] = -24;  // pit
  for (int i = 0xb0; i <= 0xbd; i++) g_attr_height[i] = -24;
}

static int TileHeight(int wx, int wy) {
  uint8 attr;
  if (player_is_indoors) {
    // Same lookup as TileDetection_Execute, without its side effects.
    attr = dung_bg2_attr_table[((wy & 0x1f8) << 3) + ((wx & 0x1f8) >> 3) + (link_is_on_lower_level ? 0x1000 : 0)];
    if (attr == 0x04 || attr == 0x0b || (attr >= 0x6c && attr <= 0x6f))
      return 16;  // solid only indoors
  } else {
    attr = Overworld_GetTileAttributeAtLocation(wx >> 3, wy);
  }
  return g_attr_height[attr];
}

static void BuildHeightMap() {
  int wx0 = (int16)BG2HOFS_copy - g_zenv.ppu->extraLeftRight, wy0 = (int16)BG2VOFS_copy;
  int tx0 = wx0 >> 3, ty0 = wy0 >> 3;  // arithmetic shift = floor
  g_frac_x = (float)(wx0 - tx0 * 8);
  g_frac_y = (float)(wy0 - ty0 * 8);
  for (int j = 0; j < g_th; j++)
    for (int i = 0; i < g_tw; i++)
      g_height[j * g_tw + i] = (uint8)(TileHeight((tx0 + i) * 8, (ty0 + j) * 8) + 128);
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

static float g_tilt;  // radians away from straight down

static void SetupCamera(Camera *cam, float aspect) {
  const float f = 15.0f * 3.14159265f / 180.0f;  // half vertical fov
  float t = g_tilt, H = (float)g_h;
  // Pick distance and target so the top and bottom screen edges hit the map edges exactly.
  float d = H / (cosf(t) * (tanf(t + f) - tanf(t - f)));
  float c = H * 0.5f - d * (sinf(t) - cosf(t) * tanf(t - f));
  float dir[3] = { 0, cosf(t), sinf(t) };  // from target to eye
  for (int i = 0; i < 3; i++) cam->eye[i] = (i == 2 ? c : 0) + d * dir[i];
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
  float proj[16] = {
    cot / aspect, 0, 0, 0,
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
  uniform sampler2D uHeight;
  uniform vec2 uFrac, uScreen;
  out vec2 vUv;
  out vec3 vPos;
  void main() {
    vec2 pixel = min(aCorner, uScreen - 1.0);
    ivec2 tile = ivec2(floor((pixel + uFrac) / 8.0));
    float h = texelFetch(uHeight, tile, 0).r * 255.0 - 128.0;
    vPos = vec3(aCorner.x - uScreen.x * 0.5, h, aCorner.y - uScreen.y * 0.5);
    vUv = aCorner / uScreen;
    gl_Position = uMvp * vec4(vPos, 1.0);
  }
);

static const char kTerrainFs[] = CODE(
  in vec2 vUv;
  in vec3 vPos;
  uniform sampler2D uColor;
  uniform float uAmbient;
  out vec4 FragColor;
  void main() {
    vec3 n = normalize(cross(dFdx(vPos), dFdy(vPos)));  // faces the camera
    vec3 L = normalize(vec3(-0.4, 1.0, 0.6));
    float shade = clamp(dot(n, L) / L.y, 0.0, 1.2);
    shade = mix(uAmbient, 1.0, shade);
    FragColor = vec4(texture(uColor, vUv).rgb * shade, 1.0);
  }
);

static const char kSpriteVs[] = CODE(
  layout(location = 0) in vec3 aPos;
  layout(location = 1) in vec2 aUv;
  uniform mat4 uMvp;
  out vec2 vUv;
  void main() {
    vUv = aUv;
    gl_Position = uMvp * vec4(aPos, 1.0);
  }
);

// Shared by sprites and the HUD overlay: show only pixels whose winning layer is uLayerId.
static const char kMaskedFs[] = CODE(
  in vec2 vUv;
  uniform sampler2D uColor;
  uniform usampler2D uLayer;
  uniform uint uLayerId;
  out vec4 FragColor;
  void main() {
    ivec2 p = ivec2(vUv * vec2(textureSize(uLayer, 0)));
    if (texelFetch(uLayer, p, 0).r != uLayerId)
      discard;
    FragColor = vec4(texture(uColor, vUv).rgb, 1.0);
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
  uniform float uNear, uFar, uFocus, uFocusRange, uBlurMax;
  out vec4 FragColor;
  float Linear(vec2 uv) {
    float z = texture(uDepth, uv).r * 2.0 - 1.0;
    return 2.0 * uNear * uFar / (uFar + uNear - z * (uFar - uNear));
  }
  void main() {
    vec2 uv = vec2(vUv.x, 1.0 - vUv.y);  // FBO is bottom-up
    vec2 texel = 1.0 / vec2(textureSize(uScene, 0));
    float radius = uBlurMax * clamp(abs(Linear(uv) - uFocus) / uFocusRange, 0.0, 1.0);
    vec3 col = texture(uScene, uv).rgb, glow = vec3(0.0);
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
    FragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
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
  g_tilt = IntMin(g_config.tilt_25d ? g_config.tilt_25d : 35, 60) * 3.14159265f / 180.0f;
  InitHeightTable();
  g_prog_terrain = Compile(kTerrainVs, kTerrainFs);
  g_prog_sprite = Compile(kSpriteVs, kMaskedFs);
  g_prog_overlay = Compile(kFullscreenVs, kMaskedFs);
  g_prog_post = Compile(kFullscreenVs, kPostFs);
  g_tex_color = NewTexture();
  g_tex_bg = NewTexture();
  g_tex_layer = NewTexture();
  g_tex_height = NewTexture();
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
  int vw = g_w + 1, vh = g_h + 1;
  float *v = malloc(vw * vh * 2 * sizeof(float));
  uint32 *idx = malloc(g_w * g_h * 6 * sizeof(uint32)), *ip = idx;
  for (int y = 0; y < vh; y++)
    for (int x = 0; x < vw; x++)
      v[(y * vw + x) * 2] = (float)x, v[(y * vw + x) * 2 + 1] = (float)y;
  for (int y = 0; y < g_h; y++)
    for (int x = 0; x < g_w; x++) {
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
  g_use_3d = g_enabled && (module == 7 || module == 9) && ppu->mode == 1 && !ppu->forcedBlank &&
             (ppu->renderFlags & kPpuRenderFlags_NewRenderer) && width == 256 + ppu->extraLeftRight * 2;
  if (!g_use_3d) {
    ppu->layerBuffer = ppu->bgOnlyBuffer = NULL;
    return;
  }
  if (width != g_alloc_w || height != g_alloc_h) {
    g_alloc_w = width, g_alloc_h = height;
    g_tw = width / 8 + 2, g_th = height / 8 + 2;
    free(g_bg_only), free(g_layer), free(g_height);
    g_bg_only = malloc(width * height * 4);
    g_layer = malloc(width * height);
    g_height = malloc(g_tw * g_th);
    BuildMesh();
  }
  memset(g_bg_only, 0, width * height * 4);
  memset(g_layer, 5, width * height);  // lines the PPU skips count as backdrop
  ppu->layerBuffer = g_layer;
  ppu->bgOnlyBuffer = g_bg_only;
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

typedef struct Rect { int x0, y0, x1, y1; } Rect;

// Group OAM entries that touch into one rect per character, so e.g. Link's head and body
// stand up together, anchored at their common bottom edge.
static int CollectSpriteRects(Rect *out) {
  Ppu *ppu = g_zenv.ppu;
  static const uint8 kSizes[8][2] = { {8, 16}, {8, 32}, {8, 64}, {16, 32}, {16, 64}, {32, 64}, {16, 32}, {16, 32} };
  int n = 0, e = ppu->extraLeftRight;
  for (int i = 0; i < 128; i++) {
    int y = ppu->oam[i * 2] >> 8;
    if (y == 0xf0)
      continue;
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

static void DrawSprites(Camera *cam) {
  Rect rects[kMaxQuads];
  int n = CollectSpriteRects(rects);
  static float verts[kMaxQuads * 6 * 5];
  float *v = verts;
  for (int i = 0; i < n; i++) {
    Rect r = rects[i];
    int fx = IntMin(IntMax((r.x0 + r.x1) / 2, 0), g_w - 1), fy = IntMin(IntMax(r.y1 - 1, 0), g_h - 1);
    float ground = g_height[(int)((fy + g_frac_y) / 8) * g_tw + (int)((fx + g_frac_x) / 8)] - 128.0f;
    float bz = r.y1 - g_h * 0.5f;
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
  if (!g_use_3d) {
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
  Upload(g_tex_color, GL_RGBA, g_w, g_h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_pixels);
  Upload(g_tex_bg, GL_RGBA, g_w, g_h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_bg_only);
  Upload(g_tex_layer, GL_R8UI, g_w, g_h, GL_RED_INTEGER, GL_UNSIGNED_BYTE, g_layer);
  Upload(g_tex_height, GL_R8, g_tw, g_th, GL_RED, GL_UNSIGNED_BYTE, g_height);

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
  glClearColor(0.04f, 0.04f, 0.07f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);
  glUseProgram(g_prog_terrain);
  glUniformMatrix4fv(glGetUniformLocation(g_prog_terrain, "uMvp"), 1, GL_FALSE, cam.mvp);
  glUniform2f(glGetUniformLocation(g_prog_terrain, "uFrac"), g_frac_x, g_frac_y);
  glUniform2f(glGetUniformLocation(g_prog_terrain, "uScreen"), (float)g_w, (float)g_h);
  glUniform1f(glGetUniformLocation(g_prog_terrain, "uAmbient"), player_is_indoors ? 0.55f : 0.7f);
  Bind(g_prog_terrain, "uColor", 0, g_tex_bg);
  Bind(g_prog_terrain, "uHeight", 1, g_tex_height);
  glBindVertexArray(g_mesh_vao);
  glDrawElements(GL_TRIANGLES, g_mesh_count, GL_UNSIGNED_INT, 0);
  DrawSprites(&cam);
  glDisable(GL_DEPTH_TEST);

  // Post-process to the window.
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, dw, dh);
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  glViewport(vx, vy, vw, vh);
  float lx = (int16)(link_x_coord - BG2HOFS_copy) + g_zenv.ppu->extraLeftRight + 8 - g_w * 0.5f;
  float lz = (int16)(link_y_coord - BG2VOFS_copy) + 16 - g_h * 0.5f;
  float focus = sqrtf(lx * lx + cam.eye[1] * cam.eye[1] + (lz - cam.eye[2]) * (lz - cam.eye[2]));
  glUseProgram(g_prog_post);
  glUniform1f(glGetUniformLocation(g_prog_post, "uNear"), cam.near_z);
  glUniform1f(glGetUniformLocation(g_prog_post, "uFar"), cam.far_z);
  glUniform1f(glGetUniformLocation(g_prog_post, "uFocus"), focus);
  glUniform1f(glGetUniformLocation(g_prog_post, "uFocusRange"), g_h * 0.6f);
  glUniform1f(glGetUniformLocation(g_prog_post, "uBlurMax"), g_config.depth_of_field ? 2.5f * vh / g_h : 0.0f);
  Bind(g_prog_post, "uScene", 0, g_fbo_color);
  Bind(g_prog_post, "uDepth", 1, g_fbo_depth);
  glBindVertexArray(g_quad_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

  // HUD and text (BG3) flat on top, unblurred.
  glUseProgram(g_prog_overlay);
  Bind(g_prog_overlay, "uColor", 0, g_tex_color);
  Bind(g_prog_overlay, "uLayer", 1, g_tex_layer);
  glUniform1ui(glGetUniformLocation(g_prog_overlay, "uLayerId"), kLayerBg3);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

  glBindVertexArray(0);
  glActiveTexture(GL_TEXTURE0);
  SDL_GL_SwapWindow(g_window);
}

void OpenGL25DRenderer_Toggle() {
  g_enabled = !g_enabled;
}

void OpenGL25DRenderer_Create(struct RendererFuncs *funcs) {
  OpenGLRenderer_Create(&g_flat, false);
  funcs->Initialize = &Init;
  funcs->Destroy = &Destroy;
  funcs->BeginDraw = &BeginDraw;
  funcs->EndDraw = &EndDraw;
}
