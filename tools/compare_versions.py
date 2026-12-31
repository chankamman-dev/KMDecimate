"""Paired performance and quality checks for two Windows kmdec builds on painted GoZ files."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
from statistics import median
import struct
import subprocess
import tempfile
import time

from test_decimate import zvr

BIN = Path(__file__).resolve().parents[1] / 'bin'


def run(program, *params):
    p = subprocess.run([program, *map(str, params)], capture_output=True, timeout=600,
                       creationflags=getattr(subprocess, 'BELOW_NORMAL_PRIORITY_CLASS', 0))
    if p.returncode:
        raise RuntimeError((p.stdout + p.stderr).decode('utf-8', 'replace')[-1500:])
    return p.stdout.decode('utf-8')


def fields(text, key):
    row = next(line for line in text.splitlines() if line.startswith(key + ' '))
    return {k: float(v) for k, v in (pair.split('=', 1) for pair in row.split()[1:])}


def sha(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1048576), b''):
            h.update(block)
    return h.hexdigest()


def chunks(path):
    tags = {}
    with path.open('rb') as f:
        f.seek(32)
        while True:
            tag, size, count = struct.unpack('<III', f.read(12))
            if not tag:
                return tags
            if size < 16:
                raise ValueError(f'bad GoZ chunk in {path}')
            tags[tag] = count
            f.seek(size - 12, 1)


def compare(a, source, tmp):
    versions = [a.base, a.candidate]
    params = ['--percent', a.percent, '--threads', a.threads, '--color', 30,
              '--coloredge', 30, '--groups', 0, '--mask', 10, '--uv', 0]
    tags = chunks(source)
    if 35001 not in tags:
        raise ValueError('expected a painted GoZ mesh')
    if a.job:
        shutil.copyfile(source, tmp / 'in.GoZ')
        params = [2, a.percent, 0, a.threads, 10, 108, 1, 0, int(30002 in tags), 0,
                  0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1]
    rows = []
    outputs = [tmp / 'old.GoZ', tmp / 'new.GoZ']
    saved = [[], []]
    for i in range(a.rounds + 1):
        for j in ([0, 1] if i == 0 or i % 2 else [1, 0]):
            if a.job:
                params[6] = 1 + 2 * i + j
                job = tmp / 'job.zvr'
                job.write_bytes(zvr(params))
                start = time.perf_counter()
                run(versions[j], job)
                wall = time.perf_counter() - start
                row = (tmp / 'log.txt').read_text(encoding='utf-8').splitlines()[-1]
                rec = dict(w.split('=', 1) for w in row.split() if '=' in w)
                if (tmp / 'status.txt').read_text().strip() != '1' or int(rec['run']) != params[6]:
                    raise RuntimeError(row)
                (tmp / 'out.GoZ').replace(outputs[j])
                t = {k: float(rec[k]) for k in ('load', 'decimate', 'save', 'in_tris',
                     'out_tris', 'passes', 'peak_commit_mib', 'color', 'mask', 'threads')}
                t.update({k: v for k, v in rec.items() if k.startswith('pass') and k[4:].isdigit()})
                t['out_verts'] = chunks(outputs[j])[10001]
                if t['color'] != 10 or t['mask'] != params[8] or t['threads'] != a.threads:
                    raise ValueError('unexpected job settings')
            else:
                start = time.perf_counter()
                log = run(versions[j], source, outputs[j], *params)
                wall = time.perf_counter() - start
                t = fields(log, 'TIMING')
            goal = round(t['in_tris'] * a.percent / 100)
            if abs(t['out_tris'] - goal) > 1:
                raise ValueError(f'target missed: {goal} vs {t["out_tris"]}')
            out = chunks(outputs[j])
            for tag in (10001, 35001, 30002):
                if tag in tags and out.get(tag) != t['out_verts']:
                    raise ValueError(f'missing or incomplete attribute {tag}')
            if i:
                rows.append(dict(round=i, build=j, wall_s=round(wall, 6), **t, sha256=sha(outputs[j])))
                if a.job or i == a.rounds:
                    saved[j].append(outputs[j].replace(tmp / f'{source.stem}_{j}_{i}.GoZ'))
            print(source.stem, i, j, t['decimate'], t['out_tris'], flush=True)
    med = [{k: median(x[k] for x in rows if x['build'] == j)
            for k in ('decimate', 'wall_s', 'peak_commit_mib')} for j in range(2)]
    quality = []
    for j in range(2):
        qs = []
        rows_for_build = [r for r in rows if r['build'] == j]
        for out in saved[j]:
            d = run(a.diff, source, out, '--samples', a.samples)
            qs.append(dict(surface=fields(d, 'DIFF'), rgb=fields(d, 'COLOR')))
            if a.job:
                rows_for_build[len(qs)-1]['quality'] = qs[-1]
                print('quality', source.stem, j, len(qs), flush=True)
        quality.append({field: {k: median(q[field][k] for q in qs)
                                for k in qs[0][field]} for field in qs[0]})
    checks = {}
    for field, key, eps in [('surface', 'rms', 0), ('surface', 'p99', 0),
                            ('rgb', 'mean', 0.002), ('rgb', 'p99', 0.02)]:
        checks[field + '_' + key] = quality[1][field][key] <= quality[0][field][key] * 1.01 + eps
    checks['rgb_over32'] = quality[1]['rgb']['over32'] <= quality[0]['rgb']['over32'] + .0005
    print('median', med, 'quality', quality, 'checks', checks, flush=True)
    return dict(mesh=source.stem, input_sha256=sha(source), mask=30002 in tags, args=params,
                runs=rows, medians=med, quality=quality, checks=checks)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('base', type=Path)
    p.add_argument('meshes', type=Path, nargs='+')
    p.add_argument('--candidate', type=Path)
    p.add_argument('--diff', type=Path, default=BIN / 'meshdiff.exe')
    p.add_argument('--rounds', type=int, default=6)
    p.add_argument('--job', action='store_true', help='run a 28-field plugin job and score every result')
    p.add_argument('--samples', type=int, default=200000)
    p.add_argument('--threads', type=int, default=16)
    p.add_argument('--percent', type=float, default=20)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    if a.candidate is None:
        a.candidate = BIN / ('KMDecimate.exe' if a.job else 'kmdec.exe')
    if a.rounds < 2 or a.samples < 1 or not 0 < a.percent <= 100:
        p.error('invalid rounds, samples or percent')
    info = dict(workers=[dict(version=run(exe, '--version').strip(), sha256=sha(exe))
                         for exe in (a.base, a.candidate)], samples=a.samples, results=[])
    if a.job:
        info['mode'] = 'job.zvr'
    with tempfile.TemporaryDirectory() as tmp, a.output.open('x', encoding='utf-8') as f:
        for source in a.meshes:
            info['results'].append(compare(a, source, Path(tmp)))
        json.dump(info, f, indent=2)
        f.write('\n')
    if not all(all(r['checks'].values()) for r in info['results']):
        raise SystemExit('quality check failed, inspect the JSON')


if __name__ == '__main__':
    main()
