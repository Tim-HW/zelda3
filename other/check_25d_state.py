#!/usr/bin/env python3
"""Check that the OpenGL-2.5D renderer never changes game state.

Builds a copy of the working tree (with a small test hook added) in a temp dir. For each
reference save it loads the save, runs some frames with 2.5D on and again with it off,
saves a snapshot, and compares the two byte for byte. Runs headless (SDL offscreen driver,
Mesa software GL), so it needs no display and can't pick up keystrokes.

Needs zelda3_assets.dat in the repo root (run make once first).

usage: python3 other/check_25d_state.py [-f FRAMES] [SLOT ...]
       python3 other/check_25d_state.py --shader-fallback
       SLOT is a reference save index (0-12, see saves/ref); default 0-11
       (save 12 starts on a screen that stays flat). About 2.5 minutes for all.
"""
import argparse, filecmp, hashlib, os, sys, tempfile

import z3harness

# Inserted into BeginDraw in src/opengl25d.c, right after g_use_3d is decided.
MARKER = '  if (!g_use_3d) {\n    ppu->layerBuffer = ppu->bgOnlyBuffer = NULL;'
HOOK = r'''  { static int frame, frames_3d; const char *slot = getenv("Z3_CHECK_SLOT");
    if (slot) {
      if (++frame == 5) {
        SaveLoadSlot(kSaveLoad_Load, 256 + atoi(slot));
        if (getenv("Z3_CHECK_FLAT")) g_enabled = false;
      }
      frames_3d += g_use_3d;
      if (frame == 5 + atoi(getenv("Z3_CHECK_FRAMES"))) {
        SaveLoadSlot(kSaveLoad_Save, 19);
        fprintf(stderr, "Z3_CHECK frames_3d=%d\n", frames_3d);
        exit(0);
      }
    } }
'''


def build(work, broken_shader=False):
  z3harness.prepare(work, None)
  z3harness.patch(work, os.path.join('src', 'opengl25d.c'), MARKER, HOOK, 'before')
  if broken_shader:  # a typo the GLSL compiler rejects, standing in for a driver that refuses a shader
    z3harness.patch(work, os.path.join('src', 'opengl25d.c'), 'uniform float uEffects, uMix;', 'uniform flot uEffects, uMix;', 'replace')
  z3harness.make(work)


def shader_fallback():
  """With a shader that won't compile, the game must keep running flat and say why."""
  with tempfile.TemporaryDirectory(prefix='z3check_') as work:
    print('building copy with a broken shader...', flush=True)
    build(work, broken_shader=True)
    r = z3harness.run(work, {'Z3_CHECK_SLOT': '0', 'Z3_CHECK_FRAMES': '60'})
    line = [l for l in r.stderr.splitlines() if l.startswith('Z3_CHECK')]
    if r.returncode:
      reason = f'exit {r.returncode}: {r.stderr.strip().splitlines()[-1] if r.stderr.strip() else "no output"}'
    elif not line or line[-1] != 'Z3_CHECK frames_3d=0':
      reason = f'2.5D still drew frames ({line[-1] if line else "no Z3_CHECK line"})'
    elif '2.5D: shader failed, staying flat' not in r.stderr:
      reason = 'no "2.5D: shader failed, staying flat" message'
    else:
      print('shader fallback: ok')
      return 0
    print(f'shader fallback: FAILED ({reason})')
    return 1


def run(work, slot, frames, flat):
  env = {'Z3_CHECK_SLOT': str(slot), 'Z3_CHECK_FRAMES': str(frames)}
  if flat:
    env['Z3_CHECK_FLAT'] = '1'
  save = os.path.join(work, 'saves', 'save19.sav')
  if os.path.exists(save):
    os.remove(save)
  r = z3harness.run(work, env)
  line = [l for l in r.stderr.splitlines() if l.startswith('Z3_CHECK')]
  if r.returncode or not line or not os.path.exists(save):
    sys.exit(f'save {slot} ({"flat" if flat else "2.5D"}) run failed (exit {r.returncode}):\n{r.stderr[-2000:]}')
  out = os.path.join(work, f'slot{slot}_{"flat" if flat else "25d"}.sav')
  os.replace(save, out)
  return out, int(line[-1].split('=')[1])


def main():
  ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
  ap.add_argument('-f', '--frames', type=int, default=300, help='frames to run after loading (default 300)')
  ap.add_argument('--shader-fallback', action='store_true', help='check that a broken shader leaves the game running flat')
  ap.add_argument('slots', nargs='*', type=int, default=list(range(12)))
  args = ap.parse_args()
  if args.shader_fallback:
    sys.exit(shader_fallback())
  failed = 0
  with tempfile.TemporaryDirectory(prefix='z3check_') as work:
    print('building patched copy...', flush=True)
    build(work)
    for slot in args.slots:
      a, n3d = run(work, slot, args.frames, flat=False)
      b, _ = run(work, slot, args.frames, flat=True)
      digest = hashlib.md5(open(a, 'rb').read()).hexdigest()[:8]
      if n3d == 0:
        print(f'save {slot}: INCONCLUSIVE, 2.5D never active (menu or unsupported screen?)')
        failed += 1
      elif filecmp.cmp(a, b, shallow=False):
        print(f'save {slot}: identical ({digest}, {n3d} frames in 2.5D)')
      else:
        print(f'save {slot}: DIFFERENT game state with 2.5D on and off')
        failed += 1
  sys.exit(1 if failed else 0)


if __name__ == '__main__':
  main()
