#!/usr/bin/env python3
"""Check that the OpenGL-2.5D renderer never changes game state.

Builds a copy of the working tree (with a small test hook added) in a temp dir. For each
reference save it loads the save, runs some frames with 2.5D on and again with it off,
saves a snapshot, and compares the two byte for byte. Runs headless (SDL offscreen driver,
Mesa software GL), so it needs no display and can't pick up keystrokes.

Needs zelda3_assets.dat in the repo root (run make once first).

usage: python3 other/check_25d_state.py [-f FRAMES] [SLOT ...]
       SLOT is a reference save index (0-12, see saves/ref); default 0-11
       (save 12 starts on a screen that stays flat). About 2.5 minutes for all.
"""
import argparse, filecmp, hashlib, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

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

INI = '''[General]
Autosave = 0
[Graphics]
OutputMethod = OpenGL-2.5D
NewRenderer = 1
[Sound]
EnableAudio = 0
'''


def build(work):
  files = subprocess.run(['git', 'ls-files', '-z', '-co', '--exclude-standard'], cwd=ROOT,
                         check=True, capture_output=True).stdout.decode().split('\0')
  for f in [f for f in files if f] + ['zelda3_assets.dat']:
    src = os.path.join(ROOT, f)
    if os.path.isfile(src):
      os.makedirs(os.path.dirname(os.path.join(work, f)), exist_ok=True)
      shutil.copy2(src, os.path.join(work, f))
  if not os.path.exists(os.path.join(work, 'zelda3_assets.dat')):
    sys.exit('zelda3_assets.dat not found: run make in the repo root first')
  path = os.path.join(work, 'src', 'opengl25d.c')
  code = open(path, newline='').read().replace('\r\n', '\n')
  if code.count(MARKER) != 1:
    sys.exit('hook marker not found in src/opengl25d.c: update MARKER in this script')
  open(path, 'w').write(code.replace(MARKER, HOOK + MARKER))
  open(os.path.join(work, 'check.ini'), 'w').write(INI)
  r = subprocess.run(['make', '-j', str(os.cpu_count() or 4), 'zelda3'], cwd=work, capture_output=True, text=True)
  if r.returncode:
    sys.exit('build failed:\n' + r.stdout[-3000:] + r.stderr[-3000:])


def run(work, slot, frames, flat):
  env = dict(os.environ, SDL_VIDEODRIVER='offscreen', LIBGL_ALWAYS_SOFTWARE='1', SDL_AUDIODRIVER='dummy',
             Z3_CHECK_SLOT=str(slot), Z3_CHECK_FRAMES=str(frames))
  env.pop('Z3_CHECK_FLAT', None)
  if flat:
    env['Z3_CHECK_FLAT'] = '1'
  save = os.path.join(work, 'saves', 'save19.sav')
  if os.path.exists(save):
    os.remove(save)
  r = subprocess.run(['./zelda3', '--config', 'check.ini'], cwd=work, env=env,
                     capture_output=True, text=True, timeout=600)
  line = [l for l in r.stderr.splitlines() if l.startswith('Z3_CHECK')]
  if r.returncode or not line or not os.path.exists(save):
    sys.exit(f'save {slot} ({"flat" if flat else "2.5D"}) run failed (exit {r.returncode}):\n{r.stderr[-2000:]}')
  out = os.path.join(work, f'slot{slot}_{"flat" if flat else "25d"}.sav')
  os.replace(save, out)
  return out, int(line[-1].split('=')[1])


def main():
  ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
  ap.add_argument('-f', '--frames', type=int, default=300, help='frames to run after loading (default 300)')
  ap.add_argument('slots', nargs='*', type=int, default=list(range(12)))
  args = ap.parse_args()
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
