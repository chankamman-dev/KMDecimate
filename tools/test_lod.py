"""Progressive chain, cache replay/validation and per-level GoZ attribute checks. Run py -3 tools/test_lod.py."""
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

from test_decimate import write_quad_goz, parse_goz_chunks

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r"""
#include "lod.h"
#include <cassert>

int wmain(int argc, wchar_t** argv) {
    assert(argc == 4);
    Mesh in = loadMesh(argv[1]);
    std::wstring path = argv[2], dir = argv[3];
    DecimateOptions opt;
    opt.groupWeight = 10;
    opt.uvWeight = 10;
    opt.colorWeight = 1;
    int scenario = _wtoi(argv[3]);
    if (scenario == 1) opt.colorWeight = 0;
    if (scenario == 2) in.C.at(0) ^= 2;
    std::vector<uint8_t> locked(in.nv(), 0), signs(in.nt(), 0);
    if (scenario == 3) { locked.at(0) = 1; opt.protectedVertices = &locked; }
    if (scenario == 4) { signs.at(0) = 1; opt.sides = &signs; }
    if (scenario == 5) opt.maxError = 1e-7;
    std::vector<size_t> targets = {4000, 8000, 2000, 4000};
    if (scenario == 6) targets = {6000};
    if (scenario == 7) targets = {1000};
    if (scenario == 8) path.clear();
    if (scenario == 9) targets = {in.nt()};
    if (scenario == 10) kmd::gCancel = true;
    bool hit = false;
    DecimateStats stats;
    auto t0 = kmd::Clock::now();
    auto emit = [&](size_t goal, const Mesh& m) {
        if (scenario == 11 && goal == 8000) {
            FILE* f = _wfopen(path.c_str(), L"wb");
            assert(f);
            fputs("another output", f);
            fclose(f);
        }
        assert(m.nt() > 0 && m.C.size() == m.nv() && m.M.size() == m.nv());
        assert(m.UV.size() == m.nt()*6 && m.G.size() == m.nt());
        validateMeshIndices(m);
        if (scenario == 5) assert(m.nt() == in.nt());
        else assert(m.nt() == goal || m.nt()+1 == goal);
        saveMesh(dir + L"-" + std::to_wstring(goal) + L".GoZ", m);
        printf("goal=%zu actual=%zu\n", goal, m.nt());
    };
    try {
        Mesh out = kmd::lod::solve(in, opt, stats, targets, path, emit, hit);
        emit(*std::min_element(targets.begin(), targets.end()), out);
        assert(stats.passes.size() == 1);
        printf("hit=%d sec=%.5f\n", int(hit), kmd::secs(t0));
    } catch (kmd::Cancelled&) { return 8; }
      catch (std::exception& e) { printf("%s\n", e.what()); return 2; }
    return 0;
}
"""


def check(work):
    cpp, exe = work / "test.cpp", work / "test.exe"
    cpp.write_text(SOURCE, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O3", "-march=x86-64-v2", "-municode", "-static", "-pthread",
                    "-Wall", "-I", ROOT / "src", cpp, "-o", exe], check=True)
    src, cache = work / "source.GoZ", work / "cache.bin"
    write_quad_goz(src, 100, 100, with_mask=True, with_uv_seam=True)

    def run(which, hit=0, rc=0):
        p = subprocess.run([exe, src, cache, str(which)], cwd=work, capture_output=True, timeout=30)
        log = p.stdout.decode("utf-8", "replace")
        assert p.returncode == rc, (p.returncode, log, p.stderr)
        if rc == 0:
            assert f"hit={hit}" in log, log
        return log

    log = run(0)
    assert log.count("goal=") == 3 and log.startswith("goal=8000"), log
    originals = {}
    for n in (8000, 4000, 2000):
        path = work / f"0-{n}.GoZ"
        originals[n] = path.read_bytes()
        model = parse_goz_chunks(path)
        assert {10001, 20001, 25001, 30002, 35001, 40001} <= model["tags"]
        assert len(model["masks"]) == len(model["verts"])
        assert len(model["uvs"]) == len(model["tris"])
        for row in model["uvs"]:
            u = row[:6:2]
            assert max(u) <= 0.405 or min(u) >= 0.595
    print("PASS ordered LOD levels in one solve, preserving UV islands, mask, paint and groups")
    clean = cache.read_bytes()
    assert len(clean) == 96 + 8 * struct.unpack_from("<Q", clean, 40)[0]
    replay_log = run(0, hit=1)
    run(6, hit=1)
    run(8)
    for n, data in originals.items():
        assert data == (work / f"0-{n}.GoZ").read_bytes() == (work / f"8-{n}.GoZ").read_bytes()
    assert cache.read_bytes() == clean
    print("PASS byte-identical replay and new prefix", log.splitlines()[-1], replay_log.splitlines()[-1])
    for scenario in (1, 2, 3, 4, 5):
        run(scenario)
        run(scenario, hit=1)
        run(0)
    run(7)
    run(0, hit=1)
    run(9, hit=1)
    print("PASS input, weights and protected feature invalidation, depth extension and exhausted chain")
    for damaged in (clean[:-1], clean + b"\0", clean[:-1] + bytes([clean[-1] ^ 1]),
                    clean[:40] + b"\xff"*8 + clean[48:]):
        cache.write_bytes(damaged)
        run(0)
        assert cache.read_bytes() == clean
    run(10, rc=8)
    assert cache.read_bytes() == clean
    # Invalid but checksummed vertex index must never be trusted.
    bad = bytearray(clean)
    struct.pack_into("<I", bad, 96, 0xffffffff)
    bad[64:96] = hashlib.sha256(bad[:64] + bad[40:48] + bad[96:]).digest()
    cache.write_bytes(bad)
    run(0, rc=2)
    cache.write_bytes(b"unrelated file")
    run(0, rc=2)
    assert cache.read_bytes() == b"unrelated file"
    cache.unlink()
    run(11, rc=2)
    assert cache.read_bytes() == b"another output" and not list(work.glob("*.tmp"))
    print("PASS corrupt/truncated cache, bad index, cancellation and unrelated file safeguards")


if __name__ == "__main__":
    folder = ROOT / "bench" / "lod"
    folder.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        check(Path(tmp))
