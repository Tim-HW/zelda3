# 2.5D Renderer: Testable Heights, Before/After Harness, Safer Settings — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the 2.5D renderer's height heuristic unit-testable and its visual changes measurable, and fix two user-facing failures (lost tilt/blur saves, crash on a rejected shader).

**Architecture:** A Python harness builds two revisions headless and diffs their solved height grids and screenshots per reference save. With that as a safety net, the height solver moves out of `src/opengl25d.c` into a GL-free, game-RAM-free module with C unit tests. Config writing becomes a pure text function with tests, and shader failure degrades to the flat picture.

**Tech Stack:** C (gcc/clang, MSVC, TCC), OpenGL 3.3 core, SDL2, Python 3 + Pillow (already in `requirements.txt`), Mesa llvmpipe for headless runs.

**Spec:** None was written; the Background section below is the spec. It comes from reading `src/opengl25d.c`, `src/config.c` and `other/check_25d_state.py` at commit `616e87f`.

## Background (the problems this plan fixes)

1. **The height heuristic can't be tested or tuned safely.** `BuildHeightMap` (`src/opengl25d.c:224-371`) mixes the region and level solver with game-RAM reads, the level cache, the camera easing and the GL upload layout. The README admits "some unusual layouts can look odd", but no change to the heuristic can be checked, except by playing the game.
2. **There is no before/after view.** `other/check_25d_state.py` only shows that game state is unchanged. Nothing shows what a renderer change did to the picture.
3. **Shift+G / Ctrl+G saves are silently lost** when the config file lacks a `Tilt =` / `DepthOfField =` line. `SaveConfigValue` (`src/config.c:549`) only rewrites an existing line, and nothing checks its `false` return. This is common with `zelda3.user.ini` files that `!include zelda3.ini`, or that were copied before this fork added those lines.
4. **Out-of-range settings wrap.** `Tilt = 300` is parsed as `(uint8)300 == 44` (`src/config.c:368-373`). The README documents 1-60 and 0-100.
5. **A shader that the driver rejects kills the game.** `Compile` calls `Die(log)`, so a GLSL quirk on one driver takes away the whole game, not just the 2.5D view.
6. The ROM (`*.sfc`) sits untracked in the repo root and isn't ignored, so `git add -A` would commit it.

Deliberately out of scope: performance work (no measured problem), more lights than 16 (no observed overflow), and the heuristic changes themselves. Those should be driven by what Task 1's harness shows.

## Prerequisites (once, before Task 1)

- `sudo apt install libsdl2-dev` (on this machine `sdl2-config` is missing, so nothing builds yet). Mesa is already installed.
- `cp "Legend of Zelda, The - A Link to the Past (USA).sfc" zelda3.sfc && make` builds `zelda3` and extracts `zelda3_assets.dat`.
- `python3 other/check_25d_state.py 0` prints `save 0: identical (...)`. This is the baseline that every task must keep.

## Global Constraints

- Code must compile with `-O2 -Werror` (gcc/clang), MSVC (`zelda3.vcxproj`) and TCC (`run_with_tcc.bat`): no VLAs, no GNU extensions such as `[a ... b]` designators or statement expressions.
- Every new `src/*.c` file goes into `zelda3.vcxproj` and `zelda3.vcxproj.filters` next to `src\opengl25d.c`. The Makefile picks it up through `$(wildcard src/*.c)`.
- The renderer never writes game state: `python3 other/check_25d_state.py` must report `identical` for saves 0-11 at the end of every task that touches `src/`.
- No ROM-derived data in git: no committed screenshots, attribute dumps or golden height files. Harness output goes to a temp directory.
- Style: 2-space indent, globals `g_` prefixed, comments explain why (match `src/opengl25d.c`).
- Commit messages start with `2.5D: ` for renderer and harness work (as in the existing history) and end with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.

## Review Focus

1. **Largest screen configuration** (`ExtendedAspectRatio` at its maximum and 240 lines) gives a 74×56 grid. Solving it must not hit the `kHeightGridMax` limit → Task 2 test `test_max_grid`.
2. **A wall run that touches the grid's bottom edge** has no region below it. It must come out as a plain 16 px obstacle, not garbage or a crash → Task 2 test `test_wall_at_grid_edge`.
3. **`--base` naming a revision whose renderer lacks the hook markers** (anything before this plan, such as `45a149d`) must stop with a message naming the marker, not compare empty output → Task 1 Step 5.
4. **Config files written by hand**: CRLF line endings, no `[Graphics]` section, a same-named key in another section. Saving must keep every other byte → Task 3 tests.
5. **A driver rejecting a 2.5D shader** must leave a playable flat game and a stderr message → Task 4 check `--shader-fallback`.

---

### Task 1: Shared headless harness and before/after compare script

**Files:**
- Create: `other/z3harness.py`
- Create: `other/compare_25d.py`
- Modify: `other/check_25d_state.py` (use the harness; its behaviour stays the same)
- Modify: `.gitignore` (add `*.sfc`, `*.smc`)
- Modify: `README.md` (2.5D section: one paragraph "Checking renderer changes" with both scripts' usage lines)

**Interfaces:**
- Produces, in `other/z3harness.py`:
  - `ROOT: str`, and `INI: str` (the check ini that is in `check_25d_state.py` today)
  - `prepare(work: str, rev: str | None) -> None`: fills `work` with the working tree (`rev=None`, using the same `git ls-files -co --exclude-standard` copy as today) or with `git archive <rev>` piped into `tar -x -C work`. It then copies `zelda3_assets.dat` and writes `check.ini`. It exits with `zelda3_assets.dat not found: run make in the repo root first` if the assets are missing.
  - `patch(work: str, relpath: str, marker: str, code: str, where: str) -> None`: `where` is `'before'`, `'after'` or `'replace'`. It normalises CRLF and exits with `hook marker not found in <relpath>: <first line of marker>` unless the marker occurs exactly once.
  - `make(work: str) -> None` (exits with the build log tail on failure)
  - `run(work: str, env: dict[str, str], timeout: int = 600) -> subprocess.CompletedProcess`: runs `./zelda3 --config check.ini` in `work` with `SDL_VIDEODRIVER=offscreen`, `LIBGL_ALWAYS_SOFTWARE=1`, `SDL_AUDIODRIVER=dummy` plus `env`.
- Produces, in `compare_25d.py`: two hook markers that later tasks must keep unchanged in `src/opengl25d.c`: `static void EndDraw() {\n` and `  SDL_GL_SwapWindow(g_window);\n}`. It also reads the renderer globals `g_height`, `g_tw`, `g_th`, `g_use_3d` (int16 ×4 per cell: height top, height bottom, shift top, shift bottom).

- [ ] **Step 1: Move `build`/`run` out of `check_25d_state.py` into `z3harness.py`, and rewrite `check_25d_state.py` on top of it**

`check_25d_state.py` keeps its CLI, MARKER, HOOK and output lines. Its `build()` becomes `prepare(work, None)`, then `patch(..., MARKER, HOOK, 'before')`, then `make(work)`.

- [ ] **Step 2: Verify the refactor kept behaviour**

Run: `python3 other/check_25d_state.py 0 3`
Expected: `save 0: identical (...)` and `save 3: identical (...)`, exit 0.

- [ ] **Step 3: Write `other/compare_25d.py`**

CLI: `compare_25d.py [--base REV] [--frames N] [--out DIR] [--expect-same] [SLOT ...]`. The defaults are `--base HEAD`, `--frames 300`, slots 0-11, and `--out` set to a fresh `tempfile.mkdtemp(prefix='z3compare_')`, whose path is printed first.

The script builds `base` (from `prepare(..., rev)`) and `new` (from `prepare(..., None)`), each patched with two hooks in `src/opengl25d.c`:
- After `static void EndDraw() {\n`: a frame counter driven by `Z3_CMP_SLOT` / `Z3_CMP_FRAMES`. At frame 5 it calls `SaveLoadSlot(kSaveLoad_Load, 256 + slot)`. On frame `5 + frames` it writes `heights.txt`: first line `g_tw g_th g_use_3d`, then `g_th` lines of `g_tw*4` space-separated ints from `g_height`. If `!g_use_3d` it then calls `exit(0)`; otherwise it sets a static flag.
- Before `  SDL_GL_SwapWindow(g_window);\n}`: if the flag is set, it reads the default framebuffer with `glReadPixels` over `GL_VIEWPORT` (GL_RGB, GL_UNSIGNED_BYTE), writes `shot.ppm` (P6), and calls `exit(0)`.

For each slot it runs both builds, then compares:
- heights: the number of cells where any of the 4 values differ, out of `g_tw*g_th`. If the grid sizes differ, every cell counts as changed.
- pixels: Pillow loads both PPMs and flips them top-to-bottom. It counts the percentage of pixels that differ, and saves `<out>/slot<N>.png` as base | new | diff mask (changed pixels in magenta) side by side.

It prints one line per slot: `save N: heights X of Y cells differ, pixels Z.Z% differ` (or `save N: flat in base/new, no screenshot`). It also writes `<out>/index.html` listing the PNGs with those lines as captions. It exits 1 only if `--expect-same` is given and any slot differs.

- [ ] **Step 4: Verify the compare script on an unchanged tree**

Run: `python3 other/compare_25d.py --expect-same 0 5`
Expected: two lines `heights 0 of ... cells differ, pixels 0.0% differ`, exit 0, and `index.html` in the printed directory showing identical halves.

- [ ] **Step 5: Verify the failure for a base without markers**

Run: `python3 other/compare_25d.py --base 45a149d 0`
Expected: exits non-zero with a message that starts `hook marker not found in src/opengl25d.c` (or, because that file doesn't exist at `45a149d`, a message naming the missing file), and no compare lines.

- [ ] **Step 6: Ignore ROMs, document, commit**

Add `*.sfc` and `*.smc` to `.gitignore`. Then `git status --short` must no longer list the `.sfc` file. Add the README paragraph.

```bash
git add other/z3harness.py other/compare_25d.py other/check_25d_state.py .gitignore README.md
git commit -m "2.5D: before/after compare harness for renderer changes"
```

---

### Task 2: Extract the height solver into a GL-free module with unit tests

**Files:**
- Create: `src/opengl25d_height.h`, `src/opengl25d_height.c`
- Create: `tests/test_height25d.c`
- Modify: `src/opengl25d.c` (remove `g_attr_height`, `InitHeightTable`, `IsLedge`, `IsBarrier`, the region/edge/ramp/cache/vote state, `AddEdge`, `LabelRegions`, `CachedLevel`, `SolveLevels`, and the solving part of `BuildHeightMap`; `g_cam_level` reads become `Height_CameraLevel()`)
- Modify: `Makefile` (a `test` target), `.gitignore` (`/tests/test_*` binaries except `.c`, `/tests/*.d`), `zelda3.vcxproj`, `zelda3.vcxproj.filters`, `README.md` (one line: `make test`)

**Interfaces:**
- Consumes: Task 1's `compare_25d.py --expect-same`, and the markers and globals it names (`g_height`, `g_tw`, `g_th`, `g_use_3d` stay in `src/opengl25d.c` with the same layout).
- Produces, in `src/opengl25d_height.h` (includes only `types.h`):

```c
enum { kHeightGridMax = 96 * 64 };
typedef struct HeightGrid {
  int gw, gh;            // grid size in tiles
  int gx0, gy0;          // world tile of cell (0,0)
  int cache_key;         // coordinate space; a change forgets cached levels
  int link_gx, link_gy;  // Link's cell; may lie outside the grid
  uint8 attr[kHeightGridMax];  // tile attributes, row-major
} HeightGrid;
// out: gw*gh*4 int16 per cell: height top, height bottom, shift top, shift bottom (world px),
// each multiplied by lift (0 = flat, 1 = full 2.5D) and rounded.
void Height_Solve(const HeightGrid *g, float lift, int16 *out);
float Height_CameraLevel(void);  // eased ground level under Link
void Height_Reset(void);         // forget cached levels and the camera level
```

- The renderer keeps `kMargin`, `kExtend` and `TileAttr`, and fills `HeightGrid` with `gx0 = tx0 - kMargin`, `gy0 = ty0 - kMargin`, and `link_gx = ((link_x_coord + 8) >> 3) - gx0` / `link_gy = ((link_y_coord + 12) >> 3) - gy0`. The cache key formula stays as it is today. The `Die("2.5D height grid too small")` check stays in the renderer. The attribute height table is filled on the first `Height_Solve` call (no GNU range initialisers). The `g_tex_attr` upload reads `grid.attr`.

- [ ] **Step 1: Write the failing tests in `tests/test_height25d.c`**

Write a plain C program with a `CHECK(cond)` macro that prints file:line and counts failures, and a `main` that runs each test and returns non-zero on failure. Write a helper `Fill(HeightGrid *g, const char *const *rows, int gh)` that maps `.`=0x00, `#`=0x01, `v`=0x29, `^`=0x28, `o`=0x20. Each test starts with `Height_Reset()`, `gx0 = gy0 = 0`, `cache_key = 0`, `lift = 1`. `H(x, y)` means the 4 out values of cell (x, y). The expected values come from the algorithm at `616e87f`. If one fails after a pure move, the move changed behaviour.

| Test | Grid (rows top to bottom), Link cell | Assertions |
|---|---|---|
| `test_flat` | 8×8 all `.`, Link (4,4) | every out value is 0 |
| `test_cliff` | 4 wide: rows 0-3 `.`, rows 4-5 `#`, rows 6-11 `.`; Link (1,9) | `H(1,1)={16,16,16,16}`, `H(1,4)={16,8,16,8}`, `H(1,5)={8,0,8,0}`, `H(1,8)={0,0,0,0}` |
| `test_cliff_lift` | same as `test_cliff`, `lift = 0.5f` | `H(1,1)={8,8,8,8}` |
| `test_ledge_south` | 4 wide: rows 0-3 `.`, row 4 `v`, rows 5-9 `.`; Link (1,7) | `H(1,1)={8,8,8,8}`, `H(1,4)={8,0,8,0}` |
| `test_ledge_north` | as above with `^`; Link (1,7) | `H(1,1)={-8,-8,-8,-8}`, `H(1,4)={-8,0,-8,0}` |
| `test_single_wall_row` | 4 wide: rows 0-3 `.`, row 4 `#`, rows 5-9 `.`; Link (1,7) | `H(1,4)={16,16,0,0}`, `H(1,1)={0,0,0,0}` |
| `test_pit` | 6×6 `.` with `o` at (2,2); Link (4,4) | `H(2,2)={-24,-24,0,0}` |
| `test_rise_cap` | 4 wide: rows 0-3 `.`, rows 4-8 `#`, rows 9-14 `.`; Link (1,12) | `H(1,1)={32,32,32,32}` (40 capped by kMaxRise) |
| `test_pocket_and_drop_cap` | 5 wide: rows 0-5 `.`, rows 6-9 `#` except `.` at (2,7), rows 10-12 `.`; Link (1,1) | `H(1,11)={-24,-24,-24,-24}` (−32 capped by kMaxDrop), `H(2,7)={-24,-24,-24,-24}` (the pocket takes the level below it) |
| `test_cache_keeps_levels` | solve `test_cliff`'s grid with Link (1,1); then solve a 4×12 all-`.` grid at `gy0 = 6` with Link (1,-5) | after the first solve `fabsf(Height_CameraLevel() - 2.4f) < 1e-4`; after the second every value is 0 (cached, not `lroundf(2.4) = 2`) |
| `test_cache_key_change` | as `test_cache_keeps_levels`, with `cache_key = 1` on the second solve | every value of the second solve is 2 |
| `test_wall_at_grid_edge` | 4 wide: rows 0-3 `.`, rows 4-5 `#` (the last rows); Link (1,1) | `H(1,4)={16,16,0,0}`, `H(1,5)={16,16,0,0}` |
| `test_max_grid` | 74×56 all `.`, Link (37,28) | every value is 0 |

- [ ] **Step 2: Add the `test` target and run it to verify it fails**

In the Makefile: `tests/test_height25d: tests/test_height25d.c src/opengl25d_height.o` linked with `-lm`, and `test:` builds and runs every test binary (stopping at the first failure). Add `test` to `.PHONY`, and add the test binaries to `clean_obj`.
Run: `make test`
Expected: FAIL, because `src/opengl25d_height.h` does not exist.

- [ ] **Step 3: Move the solver into `src/opengl25d_height.c` behind the interface above**

This is a pure move. Grid positions use `gx0 + x` / `gy0 + y` where the old code used `tx0 + x - kMargin`. `BuildHeightMap` keeps its scroll/frac bookkeeping, fills a `static HeightGrid`, and calls `Height_Solve(&grid, Lift(), g_height)`. `SetupCamera` and the focus math call `Height_CameraLevel()`. Add the new files to both vcxproj files.

- [ ] **Step 4: Run the unit tests**

Run: `make test`
Expected: all 13 tests pass, exit 0.

- [ ] **Step 5: Verify the move is pixel-identical and state-neutral**

Run: `python3 other/compare_25d.py --expect-same` and `python3 other/check_25d_state.py`
Expected: every slot `heights 0 of ... cells differ, pixels 0.0% differ`; every save `identical`.

- [ ] **Step 6: Commit**

```bash
git add src/opengl25d_height.h src/opengl25d_height.c src/opengl25d.c tests/test_height25d.c Makefile .gitignore zelda3.vcxproj zelda3.vcxproj.filters README.md
git commit -m "2.5D: height solver in its own module, with unit tests"
```

---

### Task 3: Tilt and blur saves never get lost, and settings stay in range

**Files:**
- Modify: `src/config.c:368-373` (clamping), `src/config.c:546-583` (saving), `src/config.h`
- Modify: `src/opengl25d.c` (the two `SaveConfigValue` calls pass `"Graphics"`)
- Create: `tests/test_config.c`
- Modify: `Makefile` (`tests/test_config` linked from `src/config.o src/util.o` with `$(SDLFLAGS)`; add any other object the linker reports missing), `.gitignore` if the Task 2 pattern doesn't cover it

**Interfaces:**
- Produces, in `src/config.h`:

```c
// Returns a malloc'ed copy of text with "key = value" set inside [section]: an existing line
// of that key in that section is replaced; otherwise the line goes right after the section
// header; with no such section, "[section]" and the line are appended at the end.
// Uses "\r\n" for inserted lines if text contains "\r\n", else "\n". Keys and section names
// match case-insensitively; every other byte is kept.
char *ConfigTextSetValue(const char *text, const char *section, const char *key, int value);
bool SaveConfigValue(const char *section, const char *key, int value);  // was (key, value)
```

- `SaveConfigValue` reads `g_config_file`, calls `ConfigTextSetValue`, and keeps today's temp-file + rename write. It returns false only if the file can't be read or written. A missing key is no longer a failure.

- [ ] **Step 1: Write the failing tests in `tests/test_config.c`**

Use the same `CHECK` style as Task 2. Each case calls `ConfigTextSetValue(in, "Graphics", key, v)` and uses `strcmp` against the exact expected text:

| Test | Input | Call | Expected output |
|---|---|---|---|
| `test_replace` | `"[Graphics]\nTilt = 35\nDepthOfField = 40\n"` | Tilt 45 | `"[Graphics]\nTilt = 45\nDepthOfField = 40\n"` |
| `test_insert_in_section` | `"[General]\nAutosave = 0\n[Graphics]\nOutputMethod = OpenGL-2.5D\n"` | Tilt 25 | `"[General]\nAutosave = 0\n[Graphics]\nTilt = 25\nOutputMethod = OpenGL-2.5D\n"` |
| `test_append_section` | `"[General]\nAutosave = 0"` (no final newline) | Tilt 25 | `"[General]\nAutosave = 0\n[Graphics]\nTilt = 25\n"` |
| `test_other_section_untouched` | `"[General]\nTilt = 3\n[Graphics]\nTilt = 35\n"` | Tilt 45 | `"[General]\nTilt = 3\n[Graphics]\nTilt = 45\n"` |
| `test_crlf` | `"[Graphics]\r\nOutputMethod = SDL\r\n"` | Tilt 25 | `"[Graphics]\r\nTilt = 25\r\nOutputMethod = SDL\r\n"` |
| `test_case_and_spaces` | `"[graphics]\n  tilt=35\n"` | Tilt 45 | `"[graphics]\nTilt = 45\n"` |

Write one more test, `test_clamp`, that writes `"[Graphics]\nTilt = 300\nDepthOfField = 250\n"` to a temp file and calls `ParseConfigFile(path)` (only once per process, because default keys are registered on each call). It then checks `g_config.tilt_25d == 60 && g_config.depth_of_field == 100`.

- [ ] **Step 2: Run them to verify they fail**

Run: `make test`
Expected: FAIL. `ConfigTextSetValue` is undeclared (compile error in `tests/test_config.c`).

- [ ] **Step 3: Implement `ConfigTextSetValue`, the new `SaveConfigValue`, and clamping**

When parsing `Tilt`, read the value with `strtol` into an `int` and clamp it to [1, 60]. Clamp `DepthOfField` to [0, 100]. A missing `Tilt` line still leaves 0, which `Init` maps to 35. Update the two callers in `src/opengl25d.c`.

- [ ] **Step 4: Run the tests to verify they pass**

Run: `make test`
Expected: the height tests and all 7 config tests pass.

- [ ] **Step 5: Check by hand that a save lands in an ini without the keys**

Make a copy of `zelda3.ini` with the `Tilt`/`DepthOfField` lines deleted and `OutputMethod = OpenGL-2.5D`. Run `./zelda3 --config that.ini`, load a game, and press Shift+G then Ctrl+G.
Expected: the file now has `Tilt = 45` and `DepthOfField = 70` directly under `[Graphics]`, with every other line unchanged (`diff` against the copy shows only those two added lines).

- [ ] **Step 6: Commit**

```bash
git add src/config.c src/config.h src/opengl25d.c tests/test_config.c Makefile .gitignore
git commit -m "2.5D: save tilt and blur even when the ini lacks the lines; clamp them"
```

---

### Task 4: A rejected shader falls back to the flat picture

**Files:**
- Modify: `src/opengl25d.c` (`Compile`, `Init`, `BeginDraw`, `OpenGL25DRenderer_Toggle`)
- Modify: `other/check_25d_state.py` (a `--shader-fallback` mode)

**Interfaces:**
- Consumes: `z3harness.prepare/patch/make/run` from Task 1.
- Produces: `static bool g_broken` in `src/opengl25d.c`. When it is true, `g_use_3d` is always false and Toggle does nothing.

- [ ] **Step 1: Add the failing check `--shader-fallback` to `check_25d_state.py`**

The mode builds the working tree with the existing BeginDraw hook. It also patches `src/opengl25d.c` with `'replace'`, turning `uniform float uEffects, uMix;` into `uniform flot uEffects, uMix;`. It runs slot 0 for 60 frames and passes when the process exits 0, `Z3_CHECK frames_3d=0`, and stderr contains `2.5D: shader failed, staying flat`. It prints `shader fallback: ok` or `shader fallback: FAILED (<reason>)`, and the exit status follows.

- [ ] **Step 2: Run it to verify it fails**

Run: `python3 other/check_25d_state.py --shader-fallback`
Expected: `shader fallback: FAILED`. The game exits through `Die` with the GLSL log, so the exit code is non-zero and there is no `Z3_CHECK` line.

- [ ] **Step 3: Implement the fallback**

On a compile or link error, `Compile` prints `2.5D: shader failed, staying flat:\n<log>` to stderr, deletes what it created, and returns 0. `Init` sets `g_broken` if any program is 0, skips creating the remaining 2.5D GL objects, and still returns `true` (the flat renderer is initialised). `BeginDraw` adds `!g_broken` to the `g_use_3d` condition.

- [ ] **Step 4: Run the checks**

Run: `python3 other/check_25d_state.py --shader-fallback` and then `python3 other/check_25d_state.py`
Expected: `shader fallback: ok`; then every save `identical`.

- [ ] **Step 5: Verify the picture is unchanged**

Run: `python3 other/compare_25d.py --expect-same 0 5`
Expected: both slots `heights 0 ... pixels 0.0% differ`.

- [ ] **Step 6: Commit**

```bash
git add src/opengl25d.c other/check_25d_state.py
git commit -m "2.5D: fall back to the flat picture if a shader won't compile"
```

---

## After this plan

To tune the height heuristic, run `python3 other/compare_25d.py --base <last good commit>` and look at `index.html`. Pin each layout you fix as a new row in `tests/test_height25d.c`.
