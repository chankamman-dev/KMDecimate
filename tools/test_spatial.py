"""Compile independent mesh fixtures to test the optional spatial backend."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r"""
#include "spatial.h"
#include <cassert>
#include <random>

using spatial::inspect;
using spatial::repair;
using spatial::surfaceError;
using spatial::thinWalls;

Mesh grid(int side,float h,bool reverse) {
    Mesh m;
    for (int j=0;j<=side;++j) for (int i=0;i<=side;++i)
        m.P.insert(m.P.end(),{float(i),float(j),h});
    for (int j=0;j<side;++j) for (int i=0;i<side;++i) {
        uint32_t a=j*(side+1)+i,b=a+1,c=b+side+1,d=c-1;
        if (reverse) std::swap(b,d);
        m.T.insert(m.T.end(),{a,b,c,a,c,d});
    }
    return m;
}
Mesh joined(Mesh m,const Mesh& other) {
    for (auto x:other.T) m.T.push_back(x+uint32_t(m.nv()));
    m.P.insert(m.P.end(),other.P.begin(),other.P.end());
    return m;
}
size_t count(const std::vector<uint8_t>& x) {return std::count(x.begin(),x.end(),1);}
int main() {
    auto a=grid(12,0,false),b=grid(12,0.25f,true);
    Mesh pair=joined(a,b);
    assert(count(thinWalls(pair,0.24,4))==0);
    auto mask=thinWalls(pair,0.25,4);
    assert(count(mask)==pair.nv() && mask==thinWalls(pair,0.25,1));
    assert(!count(thinWalls(joined(a,grid(12,0.25f,false)),0.3,4)));
    std::puts("PASS opposing walls, same-facing rejection and threshold equality");

    assert(std::abs(surfaceError(a,b,4,1000)-0.25)<1e-9);
    assert(surfaceError(a,a,4,999)<1e-12);
    assert(surfaceError(a,pair,1,8192)==surfaceError(pair,a,4,8192));
    assert(surfaceError(a,pair,4,8192)>0.249999);
    // 不共享面索引的孤点不是表面的一部分。
    a.P.insert(a.P.end(),{10000,10000,10000});
    assert(std::abs(surfaceError(a,b,4,1024)-0.25)<1e-9);
    std::puts("PASS sampled symmetric surface distance, isolated vertex and thread independence");

    Mesh crossing;
    crossing.P={0,0,0, 2,0,0, 0,2,0, 0.5f,0.5f,-1, 0.5f,0.5f,1, 2,2,0};
    crossing.T={0,1,2,3,4,5};
    auto r=inspect(crossing,4);
    assert(r.intersections==1 && r.boundary==6 && !r.nonmanifold);
    crossing.P={0,0,0, 2,0,0, 0,2,0, 0.5f,0.5f,0, 1.2f,0.5f,0, 0.7f,0.7f,0};
    assert(inspect(crossing,4).intersections==1);
    crossing.T={0,1,2,0,3,4};
    assert(inspect(crossing,4).intersections==1);
    assert(inspect(pair,4).intersections==0);
    // 近共面三角形分处第一、第三象限，只接触原点。沿入射边求交会放大舍入误差。
    crossing.P={.547308445f,0,.118766747f, 0,.549144268f,.119164743f, 0,0,7.91648631e-7f,
                -.36256364f,0,-.0786761418f, 0,-.10221079f,-.022178933f};
    crossing.T={0,1,2,3,4,2};
    assert(inspect(crossing,4).intersections==0);
    crossing.P={2,0,0, 0,2,0, 0,0,0, 1,1,1, .5f,.5f,-1};
    assert(inspect(crossing,4).intersections==1);
    std::puts("PASS noncoplanar and coplanar intersection, adjacent and separated surfaces");

    Mesh bad=grid(1,0,false);
    bad.T={0,1,3, 3,1,0, 0,0,3, 0,3,2};
    bad.G={11,21,31,41};
    for (int i=0;i<24;++i) bad.UV.push_back(float(i));
    bad.C={1,2,3,4}; bad.M={10,20,30,40};
    Mesh copy=bad;
    r=inspect(bad,4);
    assert(r.boundary==4 && r.degenerate==1 && r.duplicate==1 && !r.intersections);
    assert(repair(bad)==2 && repair(bad)==0);
    assert(bad.C==copy.C && bad.M==copy.M && bad.P==copy.P && bad.T==grid(1,0,false).T);
    assert(bad.G.size()==2 && bad.G[0]==11 && bad.G[1]==41);
    assert(bad.UV.size()==12 && bad.UV[5]==5 && bad.UV[6]==18 && bad.UV[11]==23);
    std::puts("PASS repair idempotence and correct UV, group, color, mask alignment");

    Mesh topo;
    topo.P={0,0,0, 1,0,0, 0,1,0, 0,-1,0, 0,0,1};
    topo.T={0,1,2, 0,1,3};
    assert(inspect(topo,4).winding==1);
    topo.T.insert(topo.T.end(),{1,0,4});
    assert(inspect(topo,4).nonmanifold==1);
    Mesh tetra;
    tetra.P=topo.P;
    tetra.T={0,2,1, 0,1,4, 0,4,2, 1,2,4};
    r=inspect(tetra,4);
    assert(!r.winding && !r.nonmanifold && !r.intersections && !r.boundary);
    std::puts("PASS winding, nonmanifold edges and closed tetrahedron");

    // 在不规则曲面上用逐三角形穷举对照最近点查询。
    Mesh random=grid(17,0,false);
    std::mt19937 gen(44);
    std::uniform_real_distribution<double> unit(0,1);
    for (size_t i=2;i<random.P.size();i+=3) random.P[i]=float(unit(gen)*0.65);
    spatial::detail::Tree tree(random,4);
    for (int i=0;i<500;++i) {
        spatial::detail::Vec q{unit(gen)*19-1, unit(gen)*19-1,unit(gen)*4-2};
        double want=1e30;
        for (size_t j=0;j<random.nt();++j)
            want=std::min(want,spatial::detail::face(random,j).distance2(q));
        assert(std::abs(want-tree.nearest2(q))<1e-14);
    }
    assert(!inspect(random,4).intersections);
    std::puts("PASS 500 BVH closest queries against brute force and uneven terrain");

    // 跨分段归并和高层 BVH。
    auto large=grid(260,0,false);
    r=inspect(large,8);
    assert(r.boundary==1040 && !r.degenerate && !r.duplicate && !r.winding && !r.intersections);
    assert(std::abs(surfaceError(large,grid(260,2,true),8,4096)-2)<1e-12);
    std::puts("PASS 135200 triangles, parallel sorting and BVH");

    bool rejected=false;
    bad.T={0,0,0}; bad.UV.clear(); bad.G.clear();
    try {repair(bad);} catch (std::runtime_error&) {rejected=true;}
    assert(rejected && bad.nt()==1);
    rejected=false;
    bad.T={0,1,1234};
    try {inspect(bad,1);} catch (std::runtime_error&) {rejected=true;}
    assert(rejected);
    rejected=false;
    bad=large; bad.T[0]=UINT32_MAX;
    try {inspect(bad,8);} catch (std::runtime_error&) {rejected=true;}
    assert(rejected);
    rejected=false;
    kmd::gCancel=true;
    try {thinWalls(a,1,8);} catch (kmd::Cancelled&) {rejected=true;}
    kmd::gCancel=false;
    assert(rejected && !inspect(a,8).intersections);
    std::puts("PASS invalid geometry rejection, cancellation and thread pool recovery");
}
"""

if __name__ == "__main__":
    scratch = ROOT / "bench" / "spatial"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        src = Path(tmp) / "check.cpp"
        exe = Path(tmp) / "check.exe"
        src.write_text(SOURCE, encoding="utf-8")
        subprocess.run(["g++", "-std=c++20", "-O3", "-march=x86-64-v2", "-static", "-pthread",
                        "-Wall", "-Wextra", "-I", ROOT / "src", src, "-o", exe], check=True)
        subprocess.run([exe], check=True, timeout=180)
