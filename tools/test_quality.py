"""离线几何回归。运行 py -3 tools/test_quality.py [kmdec.exe]。"""
from collections import Counter, defaultdict
from itertools import product
import math
from pathlib import Path
import re
import sys
import tempfile

from test_decimate import KMDEC, parse_timing, run_cmd, write_grid_obj, write_icosahedron


def read_obj(path):
    points, faces = [], []
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("v "):
            points.append(tuple(float(x) for x in line.split()[1:4]))
        if line.startswith("f "):
            faces.append(tuple(int(x.split("/")[0]) - 1 for x in line.split()[1:4]))
    return points, faces


def check_radius(src, dst, bound):
    # 不依赖核心的统计值。逐个验证原模型顶点周围至少有一个输出顶点。
    cells = defaultdict(list)

    def key(p):
        return tuple(math.floor(x / bound) for x in p)

    for p in dst:
        cells[key(p)].append(p)
    offsets = list(product((-1, 0, 1), repeat=3))
    for p in src:
        i, j, k = key(p)
        # 输入和输出 OBJ 解析成 Python double 时容忍一次 float32 的舍入。
        if not any(math.dist(p, q) <= bound + 2e-7
                   for a, b, c in offsets for q in cells.get((i+a, j+b, k+c), ())):
            raise AssertionError((p, bound))


def main(exe, tmp):
    src = tmp / "in.obj"
    dst = tmp / "out.obj"

    def dec(*args, threads=1, target=4):
        code, log = run_cmd([str(exe), str(src), str(dst), "--threads", str(threads),
                             "--tris", str(target), *map(str, args)])
        assert code == 0, log
        t = parse_timing(log)
        points, faces = read_obj(dst)
        assert len(faces) == t["out_tris"] and len(points) == t["out_verts"], log
        assert all(len(set(f)) == 3 and min(f) >= 0 and max(f) < len(points) for f in faces)
        if "--max-error" in args and args[args.index("--max-error") + 1] > 0:
            limit = args[args.index("--max-error") + 1]
            travel = float(re.search(r"max_travel=([0-9.eE+-]+)", log).group(1))
            assert 0 <= travel <= limit, log
            if len(faces) < t["in_tris"]:
                assert travel > 0
            check_radius(read_obj(src)[0], points, limit)
        return points, faces, t

    write_grid_obj(src, 24, flat=True)
    full = 24**2 * 2
    assert len(dec("--max-error", 0.01)[1]) == full
    n_half = len(dec("--max-error", 0.023)[1])
    assert 4 < n_half < full
    assert dec()[:2] == dec("--preset", 0, "--protect", 0, "--max-error", 0)[:2]
    print("PASS displacement limit and bounded midpoint fallback", full, n_half)

    # 多遍重切网格，检查累计半径和分块接缝。
    write_grid_obj(src, 180, flat=True)
    points, faces, stats = dec("--max-error", 0.012, threads=4)
    assert stats["passes"] > 1 and 4 < len(faces) < stats["in_tris"]
    print("PASS cumulative displacement across passes", int(stats["passes"]), len(faces))

    # 锐边三岔口组成的立方体。
    src.write_text(
        "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nv 0 0 1\nv 1 0 1\nv 1 1 1\nv 0 1 1\n"
        "f 4 3 2 1\nf 5 6 7 8\nf 1 2 6 5\nf 2 3 7 6\nf 3 4 8 7\nf 4 1 5 8\n",
        encoding="ascii")
    assert len(dec()[1]) < 12
    for args in (("--protect", 2), ("--preset", 1), ("--preset", 2)):
        points, faces, _ = dec(*args)
        assert len(faces) == 12 and points == read_obj(src)[0]
    print("PASS crease corners and presets")

    # 一层很窄的开放条带，所有点都在外轮廓上。
    src.write_text("".join(f"v {i} {j * 0.01} 0\n" for i in range(41) for j in (0, 1)) +
                   "".join(f"f {i} {i+2} {i+3} {i+1}\n" for i in range(1, 81, 2)), encoding="ascii")
    assert len(dec()[1]) < 80 and len(dec("--protect", 4)[1]) == 80
    print("PASS thin strip rim")

    # 20 面小零件和一个较大的独立网格，共用同一减面预算。
    write_grid_obj(src, 20, flat=True)
    part = tmp / "part.obj"
    write_icosahedron(part)
    pp, ff = read_obj(part)
    with src.open("a", encoding="ascii") as f:
        for x, y, z in pp:
            f.write(f"v {x+5} {y} {z}\n")
        for a, b, c in ff:
            f.write(f"f {a+442} {b+442} {c+442}\n")
    points, faces, _ = dec("--protect", 8)
    assert sum(all(points[i][0] > 2 for i in f) for f in faces) == 20
    print("PASS disconnected small component")

    # 单独的小模型可继续减面，打印模式下检查闭合、无重面与 Euler 示性数。
    write_icosahedron(src)
    points, faces, _ = dec("--preset", 2)
    edges = Counter(tuple(sorted((f[j], f[(j+1) % 3]))) for f in faces for j in range(3))
    assert 4 <= len(faces) < 20 and set(edges.values()) == {2}
    assert len(points) - len(edges) + len(faces) == 2
    assert len(set(tuple(sorted(f)) for f in faces)) == len(faces)
    print("PASS 3D print closed mesh", len(faces))

    write_grid_obj(src, 44)
    base = dec(target=300)
    curve = dec("--protect", 1, target=300)
    assert curve[0] != base[0] and abs(len(curve[1]) - 300) <= 1
    assert curve[:2] == dec("--preset", 1, target=300)[:2]  # 此网格没有 >=45° 锐边
    print("PASS curvature and detail preset")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="km-quality-") as tmp:
        main(sys.argv[1] if len(sys.argv) > 1 else KMDEC, Path(tmp))
