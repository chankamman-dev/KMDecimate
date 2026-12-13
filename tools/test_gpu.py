"""Compile and compare the OpenCL dense-grid kernel against the CPU path.

py -3 tools/test_gpu.py [--require-gpu]
A host without an OpenCL FP64 GPU still runs the forced-fallback test.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r"""
#include "decimate.h"
#include <chrono>
#include <random>
#include <vector>

static int pipeline(bool fallback) {
    Mesh m;
    constexpr uint32_t w = 321;
    for (uint32_t y = 0; y < w; ++y) for (uint32_t x = 0; x < w; ++x) {
        m.P.insert(m.P.end(), {float(x), float(y), 5.f * std::sin(x * .1f) * std::cos(y * .05f)});
        if (x && y) {
            uint32_t i = w * y + x;
            m.T.insert(m.T.end(), {i-w-1, i-w, i, i-w-1, i, i-1});
        }
    }
    DecimateOptions o;
    o.threads = 4;
    o.targetTris = m.nt() / 5;
    o.gpu = true;
    DecimateStats st;
    Mesh result = decimate(std::move(m), o, st);
    std::printf("Decimation: %zu triangles, GPU grids=%d, %s\n",
                result.nt(), st.gpuCalls, st.gpuStatus.c_str());
    if (fallback ? st.gpuCalls != 0 || st.gpuStatus.find("test disabled") == std::string::npos
                 : st.gpuCalls == 0) return 6;
    if (result.nt() < .95 * o.targetTris || result.nt() > 1.05 * o.targetTris) return 7;
    for (auto i : result.T) if (i >= result.nv()) return 8;
    for (float x : result.P) if (!std::isfinite(x)) return 9;
    return 0;
}

int main(int argc, char**) {
    using namespace std::chrono;
    using U = uint32_t;
    kmd::GpuGrid gpu;
    const bool fallback = argc > 1;
    std::mt19937 rng(241);
    for (size_t nt : {17u, 76913u, 1048576u, 4194304u}) {
        const size_t nv = nt / 2 + 8;
        std::vector<float> p(nv * 3);
        std::vector<U> t(nt * 3), ids(nt, UINT32_MAX);
        const float lo[] = {-31.0f, -12.5f, -4.25f};
        const int dim[] = {129, 102, 88};
        const size_t ncell = dim[0]*dim[1]*dim[2];
        std::vector<U> used(ncell, UINT32_MAX), expected(ncell, UINT32_MAX);
        for (size_t i = 0; i < p.size(); ++i)
            p[i] = lo[i%3] + (int(rng()%4096)-12)*0.015625f;
        for (size_t i = 0; i < t.size(); ++i)
            t[i] = (i/6 + rng()%7) % nv;
        // Probe exact grid planes, clamped values and nonfinite centroids.
        for (int j = 0; j < 3; ++j) {
            p[j] = lo[j] + 1.0f;
            p[3+j] = NAN;
            t[j] = 0;
            t[3+j] = 1;
        }
        const double cell = nt == 76913 ? 0.117139 : 0.5;
        const double off = nt % 2 == 0 ? 0.5 * cell : 0;
        auto start = steady_clock::now();
        if (!gpu.assign(p.data(), nv, t.data(), nt, lo, off, cell, dim, ids.data(), used.data())) {
            std::printf("CPU fallback: %s\n", gpu.status());
            if (used != expected) return 1;
            std::string reason(gpu.status());
            if (fallback && reason.find("test disabled") != std::string::npos) return pipeline(true);
            if (!fallback && (reason.find("unavailable") != std::string::npos ||
                              reason.find("OpenCL platforms") != std::string::npos)) return 77;
            return 2;
        }
        if (fallback) return 3;
        double seconds = duration<double>(steady_clock::now()-start).count();
        std::vector<U> reference(nt);
        auto& pool = globalPool();
        auto startCpu = steady_clock::now();
        pool.run(nt, pool.maxT, 65536, [&](size_t i) {
            U key = 0;
            for (int j = 0; j < 3; ++j) {
                float ctr = (p[t[3*i]*3+j] + p[t[3*i+1]*3+j] + p[t[3*i+2]*3+j])/3;
                double q = std::isfinite(ctr) ? (double(ctr) - lo[j] + off) / cell : 0.0;
                key = key * dim[j] + std::clamp(int(std::floor(q)), 0, dim[j]-1);
            }
            reference[i] = key;
            std::atomic_ref<U>(expected[key]).store(0, std::memory_order_relaxed);
        });
        double cpuSeconds = duration<double>(steady_clock::now()-startCpu).count();
        for (size_t i = 0; i < nt; ++i) if (ids[i] != reference[i]) {
            std::printf("Triangle %zu mismatch: %u GPU, %u CPU\n", i, ids[i], reference[i]);
            return 4;
        }
        if (used != expected) return 5;
        std::printf("GPU %s: %zu triangles %.3f ms incl. transfers, CPU %.3f ms, identical IDs and occupancy\n",
                    gpu.status(), nt, 1000*seconds, 1000*cpuSeconds);
    }
    return pipeline(false);
}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--require-gpu", action="store_true")
    args = parser.parse_args()
    scratch = ROOT / "bench" / "gpu"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        src = Path(tmp) / "check.cpp"
        exe = Path(tmp) / "check.exe"
        src.write_text(SOURCE, encoding="utf-8")
        subprocess.run(["g++", "-std=c++20", "-O3", "-march=x86-64-v2", "-Wall",
                        "-static", "-pthread", "-I", ROOT / "src", src, "-o", exe], check=True)
        env = os.environ.copy()
        env["KMDEC_TEST_NO_GPU"] = "1"
        subprocess.run([exe, "disabled"], check=True, env=env)
        del env["KMDEC_TEST_NO_GPU"]
        result = subprocess.run([exe], env=env)
        if result.returncode == 77 and not args.require_gpu:
            print("SKIP hardware comparison (no available FP64 GPU)")
        else:
            result.check_returncode()


if __name__ == "__main__":
    main()
