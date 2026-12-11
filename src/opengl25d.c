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
#include "opengl25d_height.h"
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
  /* How far into some light's reach p is: 1 within half its radius, fading to 0 at the radius. */ \
  /* Measured along the ground, so walls next to the light don't take more of it than the floor. */ \
  float LightReach(vec3 p) { \
    float reach = 0.0; \
    for (int i = 0; i < uNumLights; i++) \
      reach = max(reach, smoothstep(0.0, 0.5, 1.0 - length(uLightPos[i].xz - p.xz) / uLightPos[i].w)); \
    return reach; \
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
static bool g_broken;  // a 2.5D shader didn't compile: always draw flat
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

static uint8 TileAttr(int wx, int wy) {
  if (player_is_indoors) {
    // Same lookup as TileDetection_Execute, without its side effects.
    uint8 attr = dung_bg2_attr_table[((wy & 0x1f8) << 3) + ((wx & 0x1f8) >> 3) + (link_is_on_lower_level ? 0x1000 : 0)];
    return (attr == 0x04 || attr == 0x0b || (attr >= 0x6c && attr <= 0x6f)) ? 0x01 : attr;  // solid only indoors
  }
  return Overworld_GetTileAttributeAtLocation(wx >> 3, wy);
}

// kMargin: extra tiles analyzed around the screen. kExtend: terrain drawn past the screen edge,
// which fills the gaps uncovered when the ground there is lower than Link.
enum { kExtend = 64, kMargin = 12 };

static int g_scroll_x, g_scroll_y;
static HeightGrid g_grid;  // this frame's tile attributes, also uploaded for the water shader

static void BuildHeightMap() {
  int wx0 = (int16)BG2HOFS_copy - g_zenv.ppu->extraLeftRight, wy0 = (int16)BG2VOFS_copy;
  int tx0 = wx0 >> 3, ty0 = wy0 >> 3;  // arithmetic shift = floor
  g_frac_x = (float)(wx0 - tx0 * 8);
  g_frac_y = (float)(wy0 - ty0 * 8);
  g_scroll_x = wx0, g_scroll_y = wy0;
  int gw = g_tw, gh = g_th;
  if (gw * gh > kHeightGridMax)
    Die("2.5D height grid too small");
  HeightGrid *g = &g_grid;
  g->gw = gw, g->gh = gh, g->gx0 = tx0 - kMargin, g->gy0 = ty0 - kMargin;
  for (int y = 0; y < gh; y++)
    for (int x = 0; x < gw; x++)
      g->attr[y * gw + x] = TileAttr((g->gx0 + x) * 8, (g->gy0 + y) * 8);
  g->cache_key = player_is_indoors ? 2 + (link_is_on_lower_level != 0) : (overworld_area_index & 0x40) != 0;
  g->indoors = player_is_indoors != 0;
  // A change shows ~90% after 8 frames. Only when no frame was skipped since the last solve
  // (fast-forward, turbo replay): a glide across skipped frames would lag seconds behind.
  static uint8 last_frame;
  g->glide = (uint8)(frame_counter - last_frame) == 1 ? 0.25f : 0;
  last_frame = frame_counter;
  g->link_gx = ((link_x_coord + 8) >> 3) - g->gx0, g->link_gy = ((link_y_coord + 12) >> 3) - g->gy0;
  Height_Solve(g, Lift(), g_height);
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
  cam->eye[1] += Height_CameraLevel() * Lift(), cam->eye[2] += Height_CameraLevel() * Lift();  // a level L is at height L, shifted L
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
// Returns 0 if the driver rejects the code: 2.5D is optional, so the game stays flat instead of
// dying over a shader quirk of one driver.
static GLuint Compile(const char *vs_code, const char *fs_code) {
  GLuint p = glCreateProgram(), shaders[2] = { 0, 0 };
  const char *codes[2] = { vs_code, fs_code };
  char log[1024] = "";
  int ok = 1;
  for (int i = 0; i < 2 && ok; i++) {
    shaders[i] = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
    glShaderSource(shaders[i], 1, &codes[i], NULL);
    glCompileShader(shaders[i]);
    glGetShaderiv(shaders[i], GL_COMPILE_STATUS, &ok);
    if (!ok)
      glGetShaderInfoLog(shaders[i], sizeof(log), NULL, log);
    else
      glAttachShader(p, shaders[i]);
  }
  if (ok) {
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok)
      glGetProgramInfoLog(p, sizeof(log), NULL, log);
  }
  for (int i = 0; i < 2; i++)
    glDeleteShader(shaders[i]);  // only flagged while attached; 0 is ignored
  if (!ok) {
    fprintf(stderr, "2.5D: shader failed, staying flat:\n%s\n", log);
    glDeleteProgram(p);
    return 0;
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
  uniform isampler2D uHeight;
  uniform vec2 uFrac, uScreen, uScroll;
  uniform float uAmbient, uTime;
  uniform float uDark;  // dark room: how bright the game keeps what no light reaches (1 = not dark)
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
    // Side of a raised tile (a left/right step in height): the art has no pixels for it, and the
    // one column at the edge stretched up the whole side reads as a streak. Fold the raised
    // tile's own pixels down the side instead: d pixels below its top, read d pixels in from the
    // edge, bouncing within SIDE_FOLD pixels so the pattern stays inside that tile. The normal
    // shades it.
    if (!shadow && abs(n.x) > 0.5) {
      float inward = -sign(n.x);  // toward the raised tile
      vec2 hp = pixel + vec2(inward, 0.0);
      ivec2 ht = clamp(ivec2(floor((hp + uFrac) / 8.0)) + MARGIN, ivec2(0), textureSize(uHeight, 0) - 1);
      vec4 hv = vec4(texelFetch(uHeight, ht, 0));
      float top = mix(hv.x, hv.y, fract((hp.y + uFrac.y) / 8.0));
      float d = max(top - vPos.y, 0.0);
      float fold = SIDE_FOLD - abs(mod(d, 2.0 * SIDE_FOLD) - SIDE_FOLD);
      tex = texture(uColor, mv + vec2(inward * (0.5 + fold), 0.0) / vec2(textureSize(uColor, 0))).rgb;
    }
    for (int i = 0; i < uNumBlobs; i++) {
      vec2 d = (vPos.xz - uBlobs[i].xy) / uBlobs[i].zw;
      light *= 1.0 - uBlobStrength * smoothstep(1.0, 0.3, length(d));
    }
    FragColor = vec4(mix((tex + glint * vec3(0.9, 0.95, 1.0)) * light, BACKGROUND, fog), 1.0);
    // The game darkens the room outside a circle it draws around Link in screen space. uColor
    // comes without the darkness, and it is put back here around the 3D lights instead.
    if (uDark < 1.0)
      FragColor.rgb *= mix(uDark, 1.0, LightReach(vPos));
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
    col *= 1.0 - 0.2 * dot(v, v);  // vignette: corners 10% darker; stronger muddied the edges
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
  static const uint16 kShadowChars[] = { 0x28, 0x38, 0x6c, 0x6e, 0x7e };
  for (size_t i = 0; i < countof(kShadowChars); i++)
    g_obj_tags[kShadowChars[i]] = 1;
  char vs[sizeof(kTerrainVs) + 64], fs[sizeof(kTerrainFs) + 160];
  snprintf(vs, sizeof(vs), "#version 330 core\n#define MARGIN %d\n#define EXTEND %d.0\n%s",
           kMargin, kExtend, strchr(kTerrainVs, '\n') + 1);
  snprintf(fs, sizeof(fs), "#version 330 core\n#define MARGIN %d\n#define EXTEND %d.0\n#define SIDE_FOLD 6.0\n#define BACKGROUND vec3(%f, %f, %f)\n%s",
           kMargin, kExtend, kBackground[0], kBackground[1], kBackground[2], strchr(kTerrainFs, '\n') + 1);
  g_prog_terrain = Compile(vs, fs);
  g_prog_sprite = Compile(kSpriteVs, kMaskedFs);
  char post[sizeof(kPostFs) + 64];
  snprintf(post, sizeof(post), "#version 330 core\n#define HUD_LAYER %du\n%s", kLayerBg3, strchr(kPostFs, '\n') + 1);
  g_prog_post = Compile(kFullscreenVs, post);
  if (!g_prog_terrain || !g_prog_sprite || !g_prog_post) {
    g_broken = true;
    return true;  // the flat renderer is up
  }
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
  g_use_3d = !g_broken && (g_enabled || g_mix > 0) && (module == 7 || module == 9) && ppu->mode == 1 && !ppu->forcedBlank &&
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
  // A dark room subtracts white from the whole picture, except where a light cone (a subscreen
  // layer that follows Link) holds it back. The ground texture gets the room without that.
  ppu->bgOnlyNoMath = player_is_indoors && dung_want_lights_out;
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
      // Half bright about where the game's circle ends: sprites past it are dark in the game's
      // picture, and lit ground there would show them as black shapes.
      AddLight(l, link_x_coord + 8, link_y_coord + 12, 20, 0.3f, 0.24f, 0.15f, 52);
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

// How bright a dark room stays away from Link, as a fraction of the room without darkness:
// compares the game's picture with the darkness-free background over the ground far from Link.
// Lighting torches brightens the whole room; once the game drops the darkness this is 1.
static float RoomDarkness(void) {
  static float dark = 1.0f;
  if (!g_zenv.ppu->bgOnlyNoMath)
    return dark = 1.0f;
  int lx = (int16)(link_x_coord - BG2HOFS_copy) + g_zenv.ppu->extraLeftRight + 8;
  int ly = (int16)(link_y_coord - BG2VOFS_copy) + 12;
  uint32 sum_game = 0, sum_bg = 0, n = 0;
  for (int y = 0; y < g_h; y += 2) {
    for (int x = 0; x < g_w; x += 2) {
      int i = y * g_w + x;
      if (g_layer[i] > 1 || (x - lx) * (x - lx) + (y - ly) * (y - ly) < 64 * 64)
        continue;  // only BG1/BG2 ground, outside the circle
      const uint8 *a = &g_pixels[i * 4], *b = &g_bg_only[i * 4];
      sum_game += a[0] + a[1] * 2 + a[2], sum_bg += b[0] + b[1] * 2 + b[2], n++;
    }
  }
  if (n > 500 && sum_bg > 0)  // otherwise too little to go on: keep the last value
    dark = fminf((float)sum_game / sum_bg, 1.0f);
  return dark;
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
    // Feet below the screen: only the top of the character shows, and its bottom edge here is
    // somewhere up its body, so a shadow there would float on the ground with nothing above it.
    if (r->y1 > g_h)
      continue;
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
  // Stand sprites halfway between upright (like walls) and facing the camera. Facing the camera
  // keeps the pixel art unsquashed but makes characters ~1.75x as tall as the walls next to them
  // (at 35 degrees); upright keeps the flat game's proportions but squashes the art to ~57%.
  // Halfway: ~88% tall. Eased in with the tilt, so the flat view still matches the flat game.
  float lean = 0.5f * Lift(), uy = lean + (1 - lean) * cam->up[1], uz = (1 - lean) * cam->up[2], ul = sqrtf(uy * uy + uz * uz);
  uy /= ul, uz /= ul;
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
      *v++ = cx[c] - g_w * 0.5f;
      *v++ = ground + cy[c] * uy;
      *v++ = bz + cy[c] * uz;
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
    Upload(g_tex_attr, GL_R8UI, g_tw, g_th, GL_RED_INTEGER, GL_UNSIGNED_BYTE, g_grid.attr);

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
    glUniform1f(glGetUniformLocation(g_prog_terrain, "uDark"), RoomDarkness());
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
    float lz = (int16)(link_y_coord - BG2VOFS_copy) + 16 - g_h * 0.5f + Height_CameraLevel() * Lift();
    float ly = cam.eye[1] - Height_CameraLevel() * Lift();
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
  if (!g_broken)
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
  SaveConfigValue("Graphics", "Tilt", next);
}

// Steps the depth-of-field blur through 0, 20, 40, 70, 100, wrapping around.
void OpenGL25DRenderer_CycleBlur() {
  static const uint8 kSteps[] = { 0, 20, 40, 70, 100 };
  size_t i = 0;
  while (i < countof(kSteps) && kSteps[i] <= g_config.depth_of_field)
    i++;
  g_config.depth_of_field = kSteps[i < countof(kSteps) ? i : 0];
  SaveConfigValue("Graphics", "DepthOfField", g_config.depth_of_field);
}

void OpenGL25DRenderer_Create(struct RendererFuncs *funcs) {
  OpenGLRenderer_Create(&g_flat, false);
  funcs->Initialize = &Init;
  funcs->Destroy = &Destroy;
  funcs->BeginDraw = &BeginDraw;
  funcs->EndDraw = &EndDraw;
}
