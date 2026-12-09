// HD-2D-style post-process: tilt-shift blur, bloom, warm grade, vignette.
// Pure code: contains no game data. Works on whatever frame the game renders.
// Use: zelda3.ini -> OutputMethod = OpenGL, Shader = shaders/hd2d_look.glsl

#pragma parameter FOCUS_CENTER "Focus band center (0=top,1=bottom)" 0.55 0.0 1.0 0.05
#pragma parameter FOCUS_WIDTH  "Focus band half-width" 0.18 0.0 0.5 0.02
#pragma parameter BLUR_MAX     "Max blur radius (game pixels)" 2.5 0.0 6.0 0.25
#pragma parameter BLOOM        "Bloom strength" 0.35 0.0 1.0 0.05
#pragma parameter VIGNETTE     "Vignette strength" 0.35 0.0 1.0 0.05

#ifdef PARAMETER_UNIFORM
uniform float FOCUS_CENTER, FOCUS_WIDTH, BLUR_MAX, BLOOM, VIGNETTE;
#endif

#if defined(VERTEX)
in vec4 VertexCoord;
in vec4 TexCoord;
out vec2 uv;
uniform mat4 MVPMatrix;
void main() {
  gl_Position = MVPMatrix * VertexCoord;
  uv = TexCoord.xy;
}

#elif defined(FRAGMENT)
in vec2 uv;
out vec4 FragColor;
uniform sampler2D Texture;
uniform vec2 TextureSize;
uniform vec2 InputSize;

// Sample at texel centers so in-focus pixel art stays crisp.
vec3 px(vec2 p) {
  return texture(Texture, (floor(p * TextureSize) + 0.5) / TextureSize).rgb;
}

void main() {
  vec2 texel = 1.0 / TextureSize;
  vec2 screen = uv * TextureSize / InputSize;   // 0..1 over the visible image

  // Tilt-shift: sharp band in the middle, blur grows toward top/bottom.
  float d = max(abs(screen.y - FOCUS_CENTER) - FOCUS_WIDTH, 0.0);
  float radius = BLUR_MAX * smoothstep(0.0, 0.3, d);

  // 12-tap disc blur (taps collapse onto the center pixel when radius == 0).
  vec3 col = px(uv);
  vec3 glow = vec3(0.0);
  for (int i = 0; i < 12; i++) {
    float a = float(i) * 2.39996;               // golden angle spiral
    float r = sqrt(float(i + 1) / 12.0);
    vec2 o = vec2(cos(a), sin(a)) * r;
    col += px(uv + o * radius * texel);
    vec3 wide = px(uv + o * 4.0 * texel);       // fixed wide radius for bloom
    glow += max(wide - 0.6, 0.0);               // only bright parts glow
  }
  col /= 13.0;
  col += glow / 12.0 * BLOOM * 2.5;

  // Warm, slightly lifted grade.
  col = pow(col, vec3(0.95));
  col *= vec3(1.06, 1.0, 0.92);

  // Vignette.
  vec2 v = screen - 0.5;
  col *= 1.0 - VIGNETTE * dot(v, v) * 2.2;

  FragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}
#endif
