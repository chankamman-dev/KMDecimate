#pragma once
// 可选的几何预检、薄壁射线与双向表面误差。所有长度均为模型单位。
// BVH 每次只持有一个网格的索引；无显示或第三方几何库依赖。
#include "decimate.h"
#include <array>
#include <limits>

namespace spatial {
struct Report {
    size_t degenerate = 0, duplicate = 0;                // 面
    size_t boundary = 0, nonmanifold = 0, winding = 0;  // 边
    size_t intersections = 0;                           // 相交面片对
};

namespace detail {
inline void poll() {
    if (kmd::gCancel.load(std::memory_order_relaxed)) throw kmd::Cancelled();
}

struct Vec {
    double v[3];
    double operator[](int i) const { return v[i]; }
    Vec operator-(Vec b) const { return {v[0]-b[0], v[1]-b[1], v[2]-b[2]}; }
    Vec operator+(Vec b) const { return {v[0]+b[0], v[1]+b[1], v[2]+b[2]}; }
    Vec operator*(double s) const { return {v[0]*s, v[1]*s, v[2]*s}; }
    double dot(Vec b) const { return v[0]*b[0] + v[1]*b[1] + v[2]*b[2]; }
    Vec cross(Vec b) const {
        return {v[1]*b[2]-v[2]*b[1], v[2]*b[0]-v[0]*b[2], v[0]*b[1]-v[1]*b[0]};
    }
    double sq() const { return dot(*this); }
};

struct Triangle {
    Vec p[3];
    Vec normal() const { return (p[1]-p[0]).cross(p[2]-p[0]); }
    Vec center() const { return p[0]+((p[1]-p[0])+(p[2]-p[0]))*(1./3); }

    // 点在投影三角形内取法向距离，否则取三条线段最近点；也适用零面积面。
    double distance2(Vec q) const {
        Vec n = normal();
        bool inside = n.sq() > 0;
        double d2 = std::numeric_limits<double>::infinity();
        for (int i = 0; i < 3; ++i) {
            Vec e = p[(i+1)%3]-p[i], u = q-p[i];
            if (n.dot(e.cross(u)) < 0) inside = false;
            double t = e.sq() > 0 ? std::clamp(u.dot(e)/e.sq(), 0., 1.) : 0.;
            d2 = std::min(d2, (u-e*t).sq());
        }
        if (!inside) return d2;
        double h = n.dot(q-p[0]);
        return h*h/n.sq();
    }

    // 直线与三角形相交的参数，含边界。平行或无交点返回无穷大。
    double hit(Vec origin, Vec dir) const {
        Vec a = p[1]-p[0], b = p[2]-p[0], u = origin-p[0];
        Vec h = dir.cross(b), k = u.cross(a);
        constexpr double miss = std::numeric_limits<double>::infinity();
        double det = a.dot(h);
        if (!det) return miss;
        double s = u.dot(h)/det, t = dir.dot(k)/det;
        if (s < -1e-12 || t < -1e-12 || s+t > 1.+1e-12) return miss;
        return b.dot(k)/det;
    }
};

inline Vec point(const Mesh& m, size_t i) {
    const float* p = &m.P[3*i];
    return {p[0], p[1], p[2]};
}
inline Triangle face(const Mesh& m, size_t t) {
    const auto* i = &m.T[t*3];
    return {point(m, i[0]), point(m, i[1]), point(m, i[2])};
}
inline int shared(const Mesh& m, size_t a, size_t b) {
    const auto* p = &m.T[a*3];
    const auto* q = &m.T[b*3];
    int n = 0;
    for (int i = 0; i < 3; ++i) n += p[i]==q[0] || p[i]==q[1] || p[i]==q[2];
    return n;
}

struct Box {
    float lo[3], hi[3];
    Box() {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::numeric_limits<float>::max();
            hi[k] = -lo[k];
        }
    }
    void add(Vec p) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], float(p[k]));
            hi[k] = std::max(hi[k], float(p[k]));
        }
    }
    void add(const Box& b) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], b.lo[k]);
            hi[k] = std::max(hi[k], b.hi[k]);
        }
    }
    bool overlaps(const Box& b) const {
        for (int k = 0; k < 3; ++k)
            if (hi[k] < b.lo[k] || lo[k] > b.hi[k]) return false;
        return true;
    }
    double distance2(Vec p) const {
        double d2 = 0;
        for (int k = 0; k < 3; ++k) {
            double d = std::max({lo[k]-p[k], p[k]-hi[k], 0.});
            d2 += d*d;
        }
        return d2;
    }
    bool segment(Vec p, Vec dir, double a, double b) const {
        for (int k = 0; k < 3; ++k) {
            if (dir[k]==0) {
                if (p[k]<lo[k] || p[k]>hi[k]) return false;
                continue;
            }
            double l = (lo[k]-p[k])/dir[k], h = (hi[k]-p[k])/dir[k];
            a = std::max(a, std::min(l,h));
            b = std::min(b, std::max(l,h));
            if (a > b) return false;
        }
        return true;
    }
};

inline uint32_t spread(uint32_t x) {
    x = (x | x << 16) & 0x030000ffu;
    x = (x | x <<  8) & 0x0300f00fu;
    x = (x | x <<  4) & 0x030c30c3u;
    return (x | x << 2) & 0x09249249u;
}

inline void check(const Mesh& m, int threads) {
    poll();
    if (!m.nt() || m.nt() > UINT32_MAX/3 || !m.nv() || m.nv() > UINT32_MAX/3 ||
        m.T.size()%3 || m.P.size()%3 || (!m.G.empty() && m.G.size()!=m.nt()) ||
        (!m.UV.empty() && m.UV.size()!=6*m.nt()))
        throw std::runtime_error("空间分析需要非空且属性完整的三角网格");
    kmd::parallelFor(m.T.size(), threads, 65536, [&](size_t i) {
        if (m.T[i] >= m.nv()) throw std::runtime_error("空间分析发现面索引越界");
    });
    kmd::parallelFor(m.P.size(), threads, 65536, [&](size_t i) {
        if (!std::isfinite(m.P[i])) throw std::runtime_error("空间分析发现无效顶点坐标");
    });
}

// 按 Morton 码排列三角形重心，三轮并行稳定基数排序。分段前缀和确保线程数不影响同码面顺序。
inline void sortMorton(kmd::Buf<uint64_t>& keys, int threads, size_t blocks) {
    constexpr size_t bins = 1024;
    kmd::Buf<uint64_t> tmp(keys.size());
    for (unsigned shift = 32; shift < 62; shift += 10) {
        poll();
        std::vector<uint32_t> offsets(blocks*bins, 0);
        kmd::parallelBlocks(keys.size(), threads, blocks, [&](size_t b, size_t first, size_t last) {
            auto* h = offsets.data() + b*bins;
            for (size_t i = first; i < last; ++i) ++h[(keys[i] >> shift) & 1023];
        });
        uint32_t total = 0;
        for (size_t k = 0; k < bins; ++k) for (size_t b = 0; b < blocks; ++b) {
            auto& x = offsets[b*bins+k];
            uint32_t n = x;
            x = total;
            total += n;
        }
        kmd::parallelBlocks(keys.size(), threads, blocks, [&](size_t b, size_t first, size_t last) {
            auto* h = offsets.data() + b*bins;
            for (size_t i = first; i < last; ++i) tmp[h[(keys[i] >> shift) & 1023]++] = keys[i];
        });
        keys.swap(tmp);
    }
}

// 每层紧凑存放，叶节点覆盖最多 8 个三角形。保留索引而非复制顶点和属性。
struct Tree {
    const Mesh& m;
    static constexpr size_t leaf = 8;
    kmd::Buf<uint32_t> ids;
    std::vector<std::vector<Box>> level;

    Tree(const Mesh& mesh, int threads) : m(mesh) {
        poll();
        size_t blocks = std::min(m.nt(), size_t(std::clamp(threads, 1, 128))*4);
        std::vector<Box> bounds(blocks);
        kmd::parallelBlocks(m.T.size(), threads, blocks, [&](size_t b, size_t s, size_t e) {
            Box box;
            for (size_t i=s; i<e; ++i) box.add(point(m,m.T[i]));
            bounds[b]=box;
        });
        Box box;
        for (auto& b: bounds) box.add(b);
        double scale[3];
        for (int k=0; k<3; ++k)
            scale[k] = box.hi[k]>box.lo[k] ? 1024./(double(box.hi[k])-box.lo[k]) : 0.;
        {
            kmd::Buf<uint64_t> keys(m.nt());
            kmd::parallelFor(m.nt(), threads, 16384, [&](size_t i) {
                if (!(i%16384)) poll();
                Vec c = face(m,i).center();
                uint32_t code = 0;
                for (int k=0; k<3; ++k)
                    code |= spread(uint32_t(std::clamp((c[k]-box.lo[k])*scale[k],0.,1023.))) << k;
                keys[i] = (uint64_t(code)<<32) | i;
            });
            sortMorton(keys, threads, blocks);
            ids.resize(m.nt());
            kmd::parallelFor(m.nt(), threads, 65536, [&](size_t i){ ids[i]=uint32_t(keys[i]); });
        }
        level.emplace_back((ids.size()+leaf-1)/leaf);
        kmd::parallelFor(level[0].size(), threads, 512, [&](size_t j){
            if (!(j%512)) poll();
            Box b;
            for (size_t i=j*leaf; i<std::min((j+1)*leaf,ids.size()); ++i)
                for (int k=0; k<3; ++k) b.add(point(m,m.T[ids[i]*3+k]));
            level[0][j]=b;
        });
        while (level.back().size()>1) {
            poll();
            size_t k = level.size();
            level.emplace_back((level.back().size()+1)/2);
            kmd::parallelFor(level[k].size(), threads, 1024, [&](size_t i){
                Box b = level[k-1][2*i];
                if (2*i+1 < level[k-1].size()) b.add(level[k-1][2*i+1]);
                level[k][i]=b;
            });
        }
    }

    template<typename Test, typename Visit>
    void query(Test&& test, Visit&& visit) const {
        struct Entry { size_t k, id; };
        Entry stack[40] = {{level.size()-1, 0}};
        size_t n=1;
        while (n) {
            auto [k,j]=stack[--n];
            if (!test(level[k][j])) continue;
            if (k) {
                if (2*j+1 < level[k-1].size()) stack[n++]={k-1,2*j+1};
                stack[n++]={k-1,2*j};
            } else {
                for (size_t i=j*leaf; i<std::min((j+1)*leaf,ids.size()); ++i) visit(ids[i]);
            }
        }
    }
    double nearest2(Vec p) const {
        struct Entry { size_t k, id; double lower; };
        Entry stack[40]={{level.size()-1, 0, 0.}};
        size_t n=1;
        double best=std::numeric_limits<double>::infinity();
        while (n) {
            auto [k,j,lower]=stack[--n];
            if (lower >= best) continue;
            if (k) {
                Entry a{k-1,2*j,level[k-1][2*j].distance2(p)};
                if (2*j+1 < level[k-1].size()) {
                    Entry b{k-1,2*j+1,level[k-1][2*j+1].distance2(p)};
                    if (a.lower>b.lower) std::swap(a,b);
                    if (b.lower<best) stack[n++]=b;
                }
                if (a.lower<best) stack[n++]=a;
            } else {
                for (size_t i=j*leaf; i<std::min((j+1)*leaf,ids.size()); ++i)
                    best=std::min(best,face(m,ids[i]).distance2(p));
            }
        }
        return best;
    }
};

// 固定序列，不使用线程共享随机状态。
inline double jitter(uint64_t i) {
    i += 0x9e3779b97f4a7c15ULL;
    i = (i ^ (i >> 30)) * 0xbf58476d1ce4e5b9ULL;
    i = (i ^ (i >> 27)) * 0x94d049bb133111ebULL;
    return double((i ^ (i >> 31)) >> 11) * 0x1p-53;
}

inline double directed(const Mesh& src, const Mesh& dst, int threads, size_t samples) {
    Tree tree(dst, threads);
    // 小网格穷举每个角和面心；大网格按面序分层抽取。余下配额按面积分配给内部。
    size_t fixed = std::min(src.nt()*4, samples/2);
    size_t interior = samples-fixed;
    constexpr size_t stride = 128;
    std::vector<double> sums((src.nt()+stride-1)/stride);
    kmd::parallelFor(sums.size(), threads, 32, [&](size_t j) {
        if (!(j%32)) poll();
        double sum=0;
        for (size_t i=j*stride; i<std::min(src.nt(),(j+1)*stride); ++i)
            sum += std::sqrt(face(src,i).normal().sq());
        sums[j]=sum;
    });
    for (size_t i=1; i<sums.size(); ++i) sums[i]+=sums[i-1];
    if (!(sums.back()>0)) throw std::runtime_error("不能测量全为零面积的网格");
    size_t blocks=std::min(samples,size_t(std::clamp(threads,1,128))*16);
    std::vector<double> result(blocks);
    kmd::parallelBlocks(samples, threads, blocks, [&](size_t b,size_t s,size_t e){
        double worst=0;
        for (size_t i=s; i<e; ++i) {
            if (!(i%128)) poll();
            Vec p;
            if (i<fixed) {
                size_t k = std::min(src.nt()*4-1, size_t((i+jitter(i))*double(src.nt()*4)/fixed));
                Triangle tri=face(src,k/4);
                p = k%4==3 ? tri.center() : tri.p[k%4];
            } else {
                double target=std::min(std::nextafter(sums.back(),0.), sums.back()*((i-fixed+jitter(i))/interior));
                size_t j=std::upper_bound(sums.begin(),sums.end(),target)-sums.begin();
                if (j) target-=sums[j-1];
                size_t t=j*stride;
                for (; t+1<std::min(src.nt(),(j+1)*stride); ++t) {
                    target-=std::sqrt(face(src,t).normal().sq());
                    if (target<0) break;
                }
                double u=std::sqrt(jitter(i+samples)), v=jitter(i+2*samples);
                Triangle tri=face(src,t);
                p=tri.p[0] + (tri.p[1]-tri.p[0])*(u*(1-v)) + (tri.p[2]-tri.p[0])*(u*v);
            }
            worst=std::max(worst,tree.nearest2(p));
        }
        result[b]=worst;
    });
    return std::sqrt(*std::max_element(result.begin(),result.end()));
}

// 分块排序，避免一次不可中断的超长排序。每个分段有独立的临时存储。
template<class T>
inline void chunkSort(kmd::Buf<T>& a, int threads) {
    constexpr size_t step=131072;
    kmd::parallelFor((a.size()+step-1)/step, threads, 1, [&](size_t j){
        poll();
        std::sort(a.begin()+j*step, a.begin()+std::min(a.size(), (j+1)*step));
    });
    if (a.size() <= step) return;
    kmd::Buf<T> buffer(a.size());
    for (size_t width=step; width<a.size(); width*=2) {
        kmd::parallelFor((a.size()+width*2-1)/(width*2), threads, 1, [&](size_t j){
            poll();
            size_t l=j*width*2, mid=std::min(l+width,a.size()), r=std::min(l+width*2,a.size());
            std::merge(a.begin()+l,a.begin()+mid,a.begin()+mid,a.begin()+r,buffer.begin()+l);
        });
        a.swap(buffer);
    }
}

// 只合并索引三元组相同的面；保留原始序号最小者。不会把分离的顶点焊起来。
inline std::vector<uint8_t> rejected(const Mesh& m, int threads, Report& report) {
    std::vector<uint8_t> drop(m.nt(),0);
    kmd::Buf<std::array<uint32_t,4>> keys(m.nt());
    kmd::parallelFor(m.nt(),threads,8192,[&](size_t i) {
        if (!(i%8192)) poll();
        auto* p=&m.T[i*3];
        if (face(m,i).normal().sq()==0) {
            drop[i]=1;
            keys[i]={UINT32_MAX,0,0,uint32_t(i)};
        } else {
            keys[i]={p[0],p[1],p[2],uint32_t(i)};
            auto& k=keys[i];
            if (k[1]<k[0]) std::swap(k[1],k[0]);
            if (k[2]<k[1]) std::swap(k[2],k[1]);
            if (k[1]<k[0]) std::swap(k[1],k[0]);
        }
    });
    chunkSort(keys, threads);
    for (size_t i=0; i<keys.size(); ++i) {
        if (!(i%65536)) poll();
        const auto& k=keys[i];
        if (k[0]==UINT32_MAX) ++report.degenerate;
        else if (i && std::equal(k.begin(),k.begin()+3,keys[i-1].begin())) {
            ++report.duplicate;
            drop[k[3]]=1;
        }
    }
    return drop;
}

inline void edgeReport(const Mesh& m, int threads, const std::vector<uint8_t>& drop, Report& report) {
    // 去除重复面和退化面后统计无向边；最低位记录绕向。
    kmd::Buf<uint64_t> edges(m.T.size());
    kmd::parallelFor(m.nt(),threads,8192,[&](size_t t){
        if (!(t%8192)) poll();
        auto* p=&m.T[t*3];
        for (int j=0; j<3; ++j) {
            uint32_t a=p[j], b=p[(j+1)%3];
            uint64_t key=(uint64_t(std::min(a,b))<<32) | (uint64_t(std::max(a,b))<<1) | (a>b);
            edges[3*t+j]=drop[t]? UINT64_MAX : key;
        }
    });
    chunkSort(edges,threads);
    for (size_t i=0; i<edges.size() && edges[i]!=UINT64_MAX;) {
        if (!(i%65536)) poll();
        size_t j=i+1;
        while (j<edges.size() && (edges[j]>>1)==(edges[i]>>1)) ++j;
        if (j-i==1) ++report.boundary;
        else if (j-i>2) ++report.nonmanifold;
        else if (edges[i]==edges[i+1]) ++report.winding;
        i=j;
    }
}

// 平行共面的正面积重叠用面内分离轴判断；公共边、公共点本身不计为穿插。
// 其余用两个三角形的边对另一面做有界线段测试。
inline bool intersects(const Triangle& a,const Triangle& b,int common) {
    Vec na=a.normal(), nb=b.normal();
    double extent=0;
    for (int i=0; i<3; ++i)
        extent=std::max({extent,(a.p[i]-a.p[(i+1)%3]).sq(),(b.p[i]-b.p[(i+1)%3]).sq()});
    double eps=std::sqrt(extent)*1e-12;
    Vec unit=na*(1./std::sqrt(na.sq()));
    Vec unitB=nb*(1./std::sqrt(nb.sq()));
    if (unit.cross(unitB).sq() <= 1e-24) {
        if (std::abs(unit.dot(a.p[0]-b.p[0]))>eps) return false;
        auto separates=[&](Vec axis) {
            double a0=0,a1=0,b0=axis.dot(b.p[0]-a.p[0]),b1=b0;
            for (int i=1;i<3;++i) {
                double u=axis.dot(a.p[i]-a.p[0]),v=axis.dot(b.p[i]-a.p[0]);
                a0=std::min(a0,u); a1=std::max(a1,u);
                b0=std::min(b0,v); b1=std::max(b1,v);
            }
            return std::min(a1,b1)-std::max(a0,b0)<=eps*std::sqrt(axis.sq());
        };
        for (int j=0; j<3; ++j)
            if (separates(unit.cross(a.p[j]-a.p[(j+1)%3])) ||
                separates(unit.cross(b.p[j]-b.p[(j+1)%3]))) return false;
        return true;
    }
    if (common>=2) return false;
    auto crosses=[&](const Triangle& x, const Triangle& y) {
        for (int j=0; j<3; ++j) {
            Vec p=x.p[j], q1=x.p[(j+1)%3], e=q1-p;
            // 非共面、共一个顶点时，真正的相交线段必须穿过至少一条对边。
            // 跳过连接公共点的边，以免近平行面求交时端点舍入被放大成假穿插。
            if (common) {
                bool incident=false;
                for (Vec v:y.p) incident |= (p-v).sq()==0 || (q1-v).sq()==0;
                if (incident) continue;
            }
            double t=y.hit(p,e);
            if (t<0 || t>1) continue;
            // 过滤仅在顶点接触的相邻三角形，保留一条边穿过另一面内部的交点。
            Vec q=p+e*t;
            bool vertex=false;
            for (Vec v : y.p) vertex |= (q-v).sq()<=eps*eps;
            if (!vertex || (t>1e-12 && t<1.-1e-12)) return true;
        }
        return false;
    };
    return crosses(a,b) || crosses(b,a);
}

inline size_t intersections(const Mesh& m,int threads,const std::vector<uint8_t>& drop) {
    Tree tree(m,threads);
    size_t blocks=std::min(m.nt(),size_t(std::clamp(threads,1,128))*32);
    std::vector<size_t> counts(blocks);
    kmd::parallelBlocks(m.nt(),threads,blocks,[&](size_t b,size_t first,size_t last){
        size_t n=0;
        for (size_t i=first;i<last;++i) {
            if (!(i%128)) poll();
            if (drop[i]) continue;
            Triangle tri=face(m,i);
            Box box;
            for (Vec p:tri.p) box.add(p);
            tree.query([&](const Box& bounds){return bounds.overlaps(box);},[&](uint32_t j){
                if (j<=i || drop[j]) return;
                Triangle other=face(m,j);
                Box bounds;
                for (Vec p:other.p) bounds.add(p);
                if (bounds.overlaps(box) && intersects(tri,other,shared(m,i,j))) ++n;
            });
        }
        counts[b]=n;
    });
    size_t total=0;
    for (size_t x: counts) total+=x;
    return total;
}

inline int workers(int threads) {
    return threads>0?threads:int(std::max(1u,std::thread::hardware_concurrency()));
}
} // namespace detail

// 三角面心沿正反法线发射有限长射线，命中最近的非邻接反向面时保护两个面的顶点。
// 两张靠得很近但独立的反向曲面也会被保护。中点抽样不能证明全局最小壁厚。
inline std::vector<uint8_t> thinWalls(const Mesh& m,double threshold,int threads) {
    using namespace detail;
    if (!std::isfinite(threshold) || threshold<0) throw std::runtime_error("壁厚阈值无效");
    threads=workers(threads);
    check(m,threads);
    std::vector<uint8_t> mask(m.nv(),0);
    if (!threshold) return mask;
    Tree tree(m,threads);
    kmd::parallelFor(m.nt(),threads,256,[&](size_t i){
        if (!(i%256)) poll();
        Triangle tri=face(m,i);
        Vec n=tri.normal();
        if (!(n.sq()>0)) return;
        n=n*(1./std::sqrt(n.sq()));
        Vec p=tri.center();
        double limits[2]={threshold,threshold};
        uint32_t winner[2]={UINT32_MAX,UINT32_MAX};
        tree.query([&](const Box& box){ return box.segment(p,n,-limits[0],limits[1]); },[&](uint32_t j){
            if (i==j || shared(m,i,j)) return;
            double t=face(m,j).hit(p,n);
            int side=t>0;
            if (t!=0 && std::abs(t)<=limits[side]) {
                limits[side]=std::abs(t);
                winner[side]=j;
            }
        });
        for (uint32_t j:winner) if (j!=UINT32_MAX) {
            Vec other=face(m,j).normal();
            if (n.dot(other)>-0.5*std::sqrt(other.sq())) continue;
            for (int k=0; k<3; ++k) {
                std::atomic_ref<uint8_t>(mask[m.T[i*3+k]]).store(1,std::memory_order_relaxed);
                std::atomic_ref<uint8_t>(mask[m.T[j*3+k]]).store(1,std::memory_order_relaxed);
            }
        }
    });
    return mask;
}

// 双向采样距离的最大值，不是连续曲面的严格 Hausdorff 上界。
inline double surfaceError(const Mesh& a,const Mesh& b,int threads,size_t samples=100000) {
    threads=detail::workers(threads);
    detail::check(a,threads);
    detail::check(b,threads);
    if (!samples || samples>100000000) throw std::runtime_error("表面采样数无效");
    return std::max(detail::directed(a,b,threads,samples),detail::directed(b,a,threads,samples));
}

inline Report inspect(const Mesh& m,int threads) {
    threads=detail::workers(threads);
    detail::check(m,threads);
    Report report;
    auto drop=detail::rejected(m,threads,report);
    detail::edgeReport(m,threads,drop,report);
    report.intersections=detail::intersections(m,threads,drop);
    return report;
}

// 保守清理只删除重复及零面积面，不改动保留下来的顶点、角 UV、面组或绘制属性。
// 先完成检测，清理后将无面则拒绝，不原地改动失败输入。
inline size_t repair(Mesh& m) {
    int threads=detail::workers(0);
    detail::check(m,threads);
    Report report;
    auto drop=detail::rejected(m,threads,report);
    size_t removed=report.degenerate+report.duplicate;
    if (!removed) return 0;
    if (removed==m.nt()) throw std::runtime_error("清理后没有有效三角形");
    detail::poll();
    size_t dst=0;
    for (size_t i=0;i<m.nt();++i) if (!drop[i]) {
        if (dst!=i) {
            std::copy_n(&m.T[i*3],3,&m.T[dst*3]);
            if (!m.G.empty()) m.G[dst]=m.G[i];
            if (!m.UV.empty()) std::copy_n(&m.UV[i*6],6,&m.UV[dst*6]);
        }
        ++dst;
    }
    m.T.resize(dst*3);
    if (!m.G.empty()) m.G.resize(dst);
    if (!m.UV.empty()) m.UV.resize(dst*6);
    return removed;
}
} // namespace spatial
