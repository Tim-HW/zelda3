"""Shared helpers for headless zelda3 checks: copy a source tree, patch test hooks into it, build
it and run it without a display (SDL offscreen driver, Mesa software GL, no audio).

Used by check_25d_state.py and compare_25d.py. Needs zelda3_assets.dat in the repo root
(run make once first).
"""
import os, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

INI = '''[General]
Autosave = 0
[Graphics]
OutputMethod = OpenGL-2.5D
NewRenderer = 1
[Sound]
EnableAudio = 0
'''


def prepare(work, rev):
  """Fill work with the working tree (rev None) or with the committed tree of rev."""
  if rev is None:
    files = subprocess.run(['git', 'ls-files', '-z', '-co', '--exclude-standard'], cwd=ROOT,
                           check=True, capture_output=True).stdout.decode().split('\0')
    for f in files:
      src = os.path.join(ROOT, f)
      if f and os.path.isfile(src):
        os.makedirs(os.path.dirname(os.path.join(work, f)), exist_ok=True)
        shutil.copy2(src, os.path.join(work, f))
  else:
    os.makedirs(work, exist_ok=True)
    archive = subprocess.run(['git', 'archive', rev], cwd=ROOT, capture_output=True)
    if archive.returncode:
      sys.exit(f'git archive {rev} failed: {archive.stderr.decode().strip()}')
    subprocess.run(['tar', '-x', '-C', work], input=archive.stdout, check=True)
  assets = os.path.join(ROOT, 'zelda3_assets.dat')
  if not os.path.exists(assets):
    sys.exit('zelda3_assets.dat not found: run make in the repo root first')
  shutil.copy2(assets, os.path.join(work, 'zelda3_assets.dat'))
  with open(os.path.join(work, 'check.ini'), 'w') as f:
    f.write(INI)


def patch(work, relpath, marker, code, where):
  """Insert code before or after marker, or replace marker with it. The marker must occur once."""
  path = os.path.join(work, relpath)
  if not os.path.isfile(path):
    sys.exit(f'hook target missing: {relpath} does not exist in this tree')
  with open(path, newline='') as f:
    text = f.read().replace('\r\n', '\n')
  if text.count(marker) != 1:
    sys.exit(f'hook marker not found in {relpath}: {marker.splitlines()[0]!r}')
  new = {'before': code + marker, 'after': marker + code, 'replace': code}[where]
  with open(path, 'w', newline='') as f:
    f.write(text.replace(marker, new))


def make(work):
  r = subprocess.run(['make', '-j', str(os.cpu_count() or 4), 'zelda3'], cwd=work, capture_output=True, text=True)
  if r.returncode:
    sys.exit('build failed:\n' + r.stdout[-3000:] + r.stderr[-3000:])


def run(work, env, timeout=600):
  # Hook switches (Z3_*) come only from env, never from the caller's shell.
  full = {k: v for k, v in os.environ.items() if not k.startswith('Z3_')}
  full.update(SDL_VIDEODRIVER='offscreen', LIBGL_ALWAYS_SOFTWARE='1', SDL_AUDIODRIVER='dummy', **env)
  return subprocess.run(['./zelda3', '--config', 'check.ini'], cwd=work, env=full,
                        capture_output=True, text=True, timeout=timeout)
