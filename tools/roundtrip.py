#!/usr/bin/env python3
"""A document's round trip through QDOS's media on the host build: Psion
Quill writes a line to a scratch cartridge and to a Trump Card floppy, both
are ejected and put back, the line is changed and each loaded again, the
QL is reset, Quill started again and each loaded again.

    tools/roundtrip.py <rom> <quill.mdv> <work folder>

<rom> is a file in roms/ (js.rom, minerva.rom); <quill.mdv> a cartridge
with Quill 2.35 and its boot (qui235m.zip through tools/mdvtool.py add, or
the card's quill235.mdv). Run 1 FORMATs a blank cartridge (MDV2_) and a
blank disk (FLP1_) under that ROM (640 KB, the Trump Card); run 2 is the
round trip (QL_MEDIA, QL_RESET), the screen kept at each stage: the
document's line (its green text pixels, x 108-290: the cursor at either
end left out) must be the same after each load as after the first, and
different after each change; both images must hold the text.
"""
import os
import shutil
import subprocess
import sys

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = ROOT + '/components/ql/host/build/ql_host'


def run(rom, frames, out, steps, drives):
    """steps: (frame, kind, arg): key (tap), type, media ('drive:file'), reset, shot"""
    keys, types, media, resets, shots = [], [], [], [], []
    for f, kind, arg in steps:
        if kind == 'key':
            keys += ['%d:%d:1' % (f, arg), '%d:%d:0' % (f + 4, arg)]
        elif kind == 'type':
            types.append('%d:%s' % (f, arg.replace('\n', '\\n')))
        elif kind == 'media':
            media.append('%d:%s' % (f, arg))
        elif kind == 'reset':
            resets.append(str(f))
        elif kind == 'shot':
            shots.append((f + 99) // 100 * 100)
    env = dict(os.environ, QL_TRUMP=ROOT + '/roms/trumpcard.rom', QL_RAM_KB='640', QL_SHOTS='100',
               QL_KEYS=';'.join(keys), QL_TYPE='|'.join(types), QL_MEDIA=';'.join(media),
               QL_RESET=';'.join(resets))
    env.update(('QL_' + d, p) for d, p in drives.items())
    r = subprocess.run([HOST, ROOT + '/roms/' + rom, str(frames), out + '.ppm'], env=env,
                       capture_output=True, text=True)
    for f in range(100, frames + 1, 100):
        if f not in shots and os.path.exists('%s-%05d.ppm' % (out, f)):
            os.remove('%s-%05d.ppm' % (out, f))
    return r.stdout


def line(out, f):
    im = Image.open('%s-%05d.ppm' % (out, (f + 99) // 100 * 100)).convert('RGB')
    return tuple(1 if (lambda p: p[1] > 128 and p[0] < 128)(im.getpixel((x, y))) else 0
                 for y in range(56, 66) for x in range(108, 290))


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    rom, quill, work = sys.argv[1:]
    os.makedirs(work, exist_ok=True)
    q1, q2, qf = work + '/quill.mdv', work + '/scratch.mdv', work + '/scratch.img'
    shutil.copy(quill, q1)
    open(q2, 'wb').write(bytes(174930))
    open(qf, 'wb').write(bytes(737280))
    # 1: the blank media formatted under this ROM (F1 after the 640 KB RAM test: from ~650)
    run(rom, 9000, work + '/format', [(700, 'key', 57), (900, 'type', 'FORMAT mdv2_scr\n'),
                                      (3000, 'type', 'FORMAT flp1_scr\n'), (9000, 'shot', 0)],
        {'MDV2': q2, 'FLP1': qf})
    # 2: the round trip
    tag = 'JS' if rom.startswith('js') else 'MI'
    stages = [('typed', 3600), ('XXXX typed', 9300), ('mdv2 loaded after the remount', 11000),
              ('YYYY typed', 11400), ('flp1 loaded after the remount', 13000),
              ('after the reset, Quill again', 16500), ('mdv2 loaded after the reset', 18800),
              ('ZZZZ typed', 19200), ('flp1 loaded after the reset', 22000)]
    F3, S, L, ENTER, F1 = 60, 35, 24, 48, 57
    steps = [(700, 'key', F1), (1000, 'type', 'LRUN mdv1_boot\n'),
             (3200, 'type', 'ROUNDTRIP %s 4711 ON MDV AND FLP' % tag),
             (3700, 'key', F3), (3900, 'key', S), (4100, 'type', 'mdv2_rt\n'), (6200, 'key', ENTER),
             (6500, 'key', F3), (6700, 'key', S), (6900, 'type', 'flp1_rt\n'), (8200, 'key', ENTER),
             (8800, 'media', 'mdv2:'), (8800, 'media', 'flp1:'),
             (8900, 'media', 'mdv2:' + q2), (8900, 'media', 'flp1:' + qf),
             (9000, 'type', 'XXXX '), (9400, 'key', F3), (9600, 'key', L), (9900, 'type', 'mdv2_rt\n'),
             (11200, 'type', 'YYYY '), (11500, 'key', F3), (11700, 'key', L), (11900, 'type', 'flp1_rt\n'),
             (13500, 'reset', 0), (14200, 'key', F1), (14500, 'type', 'LRUN mdv1_boot\n'),
             (16800, 'key', F3), (17000, 'key', L), (17200, 'type', 'mdv2_rt\n'),
             (19000, 'type', 'ZZZZ '), (19300, 'key', F3), (19500, 'key', L), (19700, 'type', 'flp1_rt\n')]
    steps += [(f, 'shot', 0) for _, f in stages]
    print(run(rom, 22000, work + '/rt', steps, {'MDV1': q1, 'MDV2': q2, 'FLP1': qf}).strip())
    ref = line(work + '/rt', stages[2][1])
    ok = any(ref)
    for what, f in stages:
        same = line(work + '/rt', f) == ref
        want = not ('typed' in what and what != 'typed') and 'Quill again' not in what
        print('  %-34s frame %5d: %s %s' % (what, f, 'the same' if same else 'different',
                                             '' if same == want else '<- WRONG'))
        ok = ok and same == want
    for path in (q2, qf):
        n = open(path, 'rb').read().count(b'ROUNDTRIP')
        print('  %s: the text %d times' % (os.path.basename(path), n))
        ok = ok and n > 0
    print('round trip all right' if ok else 'ROUND TRIP PROBLEMS')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
