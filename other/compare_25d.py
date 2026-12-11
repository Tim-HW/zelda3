#!/usr/bin/env python3
"""Compare what the OpenGL-2.5D renderer draws in two revisions.

Builds the base revision (default HEAD) and the working tree in temp dirs, with a small test
hook added. For each reference save it loads the save, runs some frames, then dumps the solved
height grid and a screenshot of the 2.5D view. Prints how many height cells and pixels changed,
and writes base | new | diff images plus an index.html to the output directory.
Runs headless (SDL offscreen driver, Mesa software GL). Needs zelda3_assets.dat in the repo
root (run make once first). Screenshots stay on your machine: they show the game's graphics.

usage: python3 other/compare_25d.py [--base REV] [--frames N] [--out DIR] [--expect-same] [SLOT ...]
       SLOT is a reference save index (0-12, see saves/ref), or SAVE@FRAME to play that save's
       replay (turbo: one frame drawn in 128) and shoot at that drawn frame. The default is
       0-11 plus DARK_ROOMS: none of the saves starts in a dark room.
"""
import argparse, html, os, shutil, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

from PIL import Image, ImageChops

import z3harness

TARGET = os.path.join('src', 'opengl25d.c')
# Start of EndDraw: count frames, load the save, dump the height grid on the last frame.
START_MARKER = 'static void EndDraw() {\n'
START_HOOK = r'''  static int z3_cmp_frame, z3_cmp_shoot;
  { const char *slot = getenv("Z3_CMP_SLOT");
    if (slot) {
      if (++z3_cmp_frame == 5)
        SaveLoadSlot(getenv("Z3_CMP_REPLAY") ? kSaveLoad_Replay : kSaveLoad_Load, 256 + atoi(slot));
      if (z3_cmp_frame == 5 + atoi(getenv("Z3_CMP_FRAMES"))) {
        FILE *f = fopen("heights.txt", "w");
        int tw = g_height ? g_tw : 0, th = g_height ? g_th : 0;
        fprintf(f, "%d %d %d\n", tw, th, g_use_3d);
        for (int y = 0; y < th; y++)
          for (int x = 0; x < tw * 4; x++)
            fprintf(f, x == tw * 4 - 1 ? "%d\n" : "%d ", g_height[y * tw * 4 + x]);
        fclose(f);
        if (!g_use_3d)
          exit(0);
        z3_cmp_shoot = 1;
      }
    } }
'''
# End of EndDraw, before the swap: the finished picture is in the back buffer.
END_MARKER = '  SDL_GL_SwapWindow(g_window);\n}'
END_HOOK = r'''  if (z3_cmp_shoot) {
    GLint vp[4];
    glGetIntegerv(GL_VIEWPORT, vp);
    uint8 *px = malloc(vp[2] * vp[3] * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(vp[0], vp[1], vp[2], vp[3], GL_RGB, GL_UNSIGNED_BYTE, px);
    FILE *f = fopen("shot.ppm", "wb");
    fprintf(f, "P6 %d %d 255\n", vp[2], vp[3]);
    fwrite(px, 1, vp[2] * vp[3] * 3, f);
    fclose(f);
    exit(0);
  }
'''


# Replay frames in dark rooms (lamp only; lamp with an enemy nearby; torches partly lit).
DARK_ROOMS = ['5@400', '4@280', '0@265']


def build(work, rev):
  z3harness.prepare(work, rev)
  z3harness.patch(work, TARGET, START_MARKER, START_HOOK, 'after')
  z3harness.patch(work, TARGET, END_MARKER, END_HOOK, 'before')
  z3harness.make(work)


def run(work, slot, frames, raw, name):
  """Runs one save; returns (grid size, cells as tuples, 2.5D active, screenshot path or None)."""
  for f in ('heights.txt', 'shot.ppm'):
    if os.path.exists(os.path.join(work, f)):
      os.remove(os.path.join(work, f))
  save, _, at = slot.partition('@')
  env = {'Z3_CMP_SLOT': save, 'Z3_CMP_FRAMES': at or str(frames)}
  if at:
    env['Z3_CMP_REPLAY'] = '1'
  r = z3harness.run(work, env)
  slot = slot.replace('@', 'r')  # file names
  heights = os.path.join(work, 'heights.txt')
  if r.returncode or not os.path.exists(heights):
    sys.exit(f'save {slot} ({name}) run failed (exit {r.returncode}):\n{r.stderr[-2000:]}')
  with open(heights) as f:
    tw, th, active = map(int, f.readline().split())
    values = [int(v) for v in f.read().split()]
  cells = [tuple(values[i:i + 4]) for i in range(0, len(values), 4)]
  shutil.copy2(heights, os.path.join(raw, f'slot{slot}_{name}_heights.txt'))
  shot = None
  if active:
    shot = os.path.join(raw, f'slot{slot}_{name}.png')
    Image.open(os.path.join(work, 'shot.ppm')).transpose(Image.Transpose.FLIP_TOP_BOTTOM).save(shot)
  return (tw, th), cells, bool(active), shot


def compare_images(a_path, b_path, out_path):
  """Saves base | new | diff mask side by side; returns the percentage of pixels that differ."""
  a, b = Image.open(a_path).convert('RGB'), Image.open(b_path).convert('RGB')
  if a.size == b.size:
    changed = ImageChops.difference(a, b).convert('L').point(lambda v: 255 if v else 0)
    percent = 100.0 * changed.histogram()[255] / (a.width * a.height)
  else:
    changed = Image.new('L', b.size, 255)
    percent = 100.0
  mask = Image.new('RGB', changed.size)
  mask.paste((255, 0, 255), mask=changed)
  sheet = Image.new('RGB', (a.width + b.width + mask.width, max(a.height, b.height)))
  sheet.paste(a, (0, 0))
  sheet.paste(b, (a.width, 0))
  sheet.paste(mask, (a.width + b.width, 0))
  sheet.save(out_path)
  return percent


def main():
  ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
  ap.add_argument('--base', default='HEAD', help='revision to compare against (default HEAD)')
  ap.add_argument('-f', '--frames', type=int, default=300, help='frames to run after loading (default 300)')
  ap.add_argument('--out', help='output directory (default: a new temp dir)')
  ap.add_argument('--expect-same', action='store_true', help='exit 1 if any save differs')
  ap.add_argument('slots', nargs='*', default=[str(i) for i in range(12)] + DARK_ROOMS)
  args = ap.parse_args()
  for slot in args.slots:
    save, at, frame = slot.partition('@')
    if not save.isdigit() or (at and not frame.isdigit()):
      ap.error(f'bad slot {slot!r}: want SAVE or SAVE@FRAME')
  out = args.out or tempfile.mkdtemp(prefix='z3compare_')
  raw = os.path.join(out, 'raw')
  os.makedirs(raw, exist_ok=True)
  print(f'output: {out}', flush=True)

  rows, differs = [], 0
  with tempfile.TemporaryDirectory(prefix='z3cmp_base_') as base, \
       tempfile.TemporaryDirectory(prefix='z3cmp_new_') as new:
    print(f'building {args.base} and the working tree...', flush=True)
    build(base, args.base)
    build(new, None)
    with ThreadPoolExecutor(2) as pool:
      for slot in args.slots:
        jobs = [pool.submit(run, base, slot, args.frames, raw, 'base'), pool.submit(run, new, slot, args.frames, raw, 'new')]
        (size_a, cells_a, on_a, shot_a), (size_b, cells_b, on_b, shot_b) = [j.result() for j in jobs]
        if size_a != size_b:
          changed_cells = max(len(cells_a), len(cells_b))
        else:
          changed_cells = sum(x != y for x, y in zip(cells_a, cells_b))
        image = None
        if on_a and on_b:
          image = f'slot{slot.replace("@", "r")}.png'
          percent = compare_images(shot_a, shot_b, os.path.join(out, image))
          line = f'save {slot}: heights {changed_cells} of {len(cells_b)} cells differ, pixels {percent:.1f}% differ'
          same = changed_cells == 0 and percent == 0
        else:
          flat = ' and '.join(n for n, on in (('base', on_a), ('new', on_b)) if not on)
          line = f'save {slot}: flat in {flat}, no screenshot'
          same = on_a == on_b and cells_a == cells_b
        differs += not same
        print(line, flush=True)
        rows.append((line, image))

  with open(os.path.join(out, 'index.html'), 'w') as f:
    f.write(f'<!DOCTYPE html><meta charset="utf-8"><title>2.5D compare: {html.escape(args.base)} vs working tree</title>\n'
            '<style>body{background:#222;color:#ddd;font:14px sans-serif}img{image-rendering:pixelated;max-width:100%}</style>\n'
            f'<h1>{html.escape(args.base)} | working tree | changed pixels</h1>\n')
    for line, image in rows:
      f.write(f'<figure>{f"<img src={image!r}>" if image else ""}<figcaption>{html.escape(line)}</figcaption></figure>\n')
  sys.exit(1 if args.expect_same and differs else 0)


if __name__ == '__main__':
  main()
