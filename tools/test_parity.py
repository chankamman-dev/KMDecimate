"""Check deterministic mesh and attribute parity against a reference worker."""
import argparse
import tempfile
from pathlib import Path
from compare_versions import BIN, run, sha
from test_decimate import write_quad_goz, write_grid_obj


def check(a, d):
    src = d / 'surface.obj'
    paint = d / 'paint.GoZ'
    attrs = d / 'attrs.GoZ'
    write_grid_obj(src, 96)
    write_quad_goz(attrs, 128, 96, with_mask=True, with_uv_seam=True)
    run(BIN / 'meshgen.exe', src, paint, '--levels', 1, '--amp', 0.3, '--paint', 12)
    cases = [
        (src, 20, []),
        (paint, 20, []),
        (paint, 5, []),
        (paint, 50, ['--preset', 1, '--protect', 15]),
        (paint, 30, ['--max-error', 0.05]),
        (attrs, 20, ['--groups', 10, '--uv', 10]),
        (attrs, 10, ['--mask', 0, '--uv', 10]),
        (attrs, 10, ['--preset', 2, '--groups', 10]),
    ]
    for i, (source, pct, extra) in enumerate(cases):
        digests = []
        for exe in [a.base, a.candidate]:
            out = d / 'out.GoZ'
            run(exe, source, out, '--threads', 1, '--percent', pct,
                '--color', 30, '--coloredge', 30, *extra)
            digests.append(sha(out))
            out.unlink()
        print('case', i + 1, source.name, pct, *extra, *digests)
        if digests[0] != digests[1]:
            raise RuntimeError('different single-thread results')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', type=Path)
    parser.add_argument('--candidate', type=Path, default=BIN / 'KMDecimate.exe')
    with tempfile.TemporaryDirectory() as folder:
        check(parser.parse_args(), Path(folder))
