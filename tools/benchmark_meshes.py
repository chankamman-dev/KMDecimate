"""Recreate the painted benchmark meshes (NumPy is needed only to write the Mask16 ramp)."""
import argparse
from math import cos, pi, sin
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import numpy as np
from compare_versions import BIN, run, sha


def torus(path, n, m, distortion):
    def index(i, j):
        return (i % n) * m + (j % m) + 1

    with path.open('w', encoding='ascii') as f:
        for i in range(n):
            a = i * 2 * pi / n
            a += distortion * sin(a)
            for j in range(m):
                b = j * 2 * pi / m
                r = .52 + .15*sin(5*a) + .055*cos(11*a + 3*b) + .02*sin(7*b + 2*a)
                x = (1.6 + r*cos(b))*cos(a)
                y = (1.6 + r*cos(b))*sin(a)
                z = .36*cos(3*a) + r*sin(b)
                print('v %.8f %.8f %.8f' % (x, y, z), file=f)
        for i in range(n):
            for j in range(m):
                a, b = index(i, j), index(i+1, j)
                c, d = index(i+1, j+1), index(i, j+1)
                print('f', a, b, c, file=f)
                print('f', a, c, d, file=f)


def add_mask(path):
    with path.open('r+b') as f:
        f.seek(32)
        while True:
            tag, size, count = struct.unpack('<IIQ', f.read(16))
            if tag == 10001 and size == count * 12 + 16:
                break
            if not tag or size < 16:
                raise ValueError('invalid points chunk')
            f.seek(size - 16, 1)
        x = np.fromfile(f, dtype='<f4', count=count*3)[::3]
        mask = (np.clip((1.65 - x)*4, 0, 1) * 65535).astype('<u2')
        f.seek(-16, 2)
        if f.read(16) != bytes(16):
            raise ValueError('missing terminator')
        f.seek(-16, 2)
        f.write(struct.pack('<IIQ', 30002, 16 + count*2, count))
        mask.tofile(f)
        f.write(bytes(16))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('target', type=Path, help='new output folder')
    folder = parser.parse_args().target
    folder.mkdir(parents=True)
    with TemporaryDirectory() as tmp:
        for name, n, m, amp, paint, distortion in [
            ('small', 128, 80, .30, 12, 0),
            ('large', 256, 160, .22, 16, .65),
            ('mask', 384, 256, .25, 14, .76),
        ]:
            src = Path(tmp) / (name + '.obj')
            dest = folder / (name + '.GoZ')
            torus(src, n, m, distortion)
            run(BIN / 'meshgen.exe', src, dest, '--levels', 3, '--amp', amp, '--paint', paint)
            if name == 'mask':
                add_mask(dest)
            print(name, sha(dest))
