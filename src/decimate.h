// 多线程二次误差（QEM）边折叠减面。
//
// 做法：按包围盒把三角形切成很多块，块与块交界的顶点锁住，各块各自建堆、并行折叠。
// 所有块共用同一个误差阈值 τ，一轮一轮往上抬，所以细节多的地方自然留得多（全局自适应），
// 不会出现"每块平均减同样比例"的问题。第一遍停在目标的 (1+slack) 倍，
// 第二遍把网格错开半格重新切块（上一遍的接缝落进块内部被正常处理），收到精确目标。
// threads=1 时退化成经典的单线程全局堆 QEM，用来做对照。
#pragma once
#include "meshio.h"
#include "gpu.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <span>
#include <thread>

struct DecimateOptions {
    int preset = 0;            // 0 原始，1 细节，2 3D 打印
    int protect = 0;           // 位开关叠加预设：1 曲率，2 锐边，4 薄片，8 小零件
    double maxError = 0;       // 模型单位，0 关闭。约束原顶点随折叠的累计位移，不是采样的表面误差
    int features() const { return protect | (preset == 2 ? 15 : preset == 1 ? 3 : 0); }
    const std::vector<uint8_t>* protectedVertices = nullptr; // 初始网格的额外永久锁定点
    const std::vector<uint8_t>* sides = nullptr; // 每面三个轴向的正反标志
    bool gpu = false;         // OpenCL 稠密网格分块实验，失败后整遍用 CPU 重算
    double memoryMiB = 0;     // 计算前预估上限，0 自动
    size_t targetTris = 0;
    int threads = 0;            // 0 = 全部逻辑核
    int chunksPerThread = 6;    // 每个线程至少分到的块数（越多负载越均衡，接缝越多）
    size_t partTris = 0;    // 大模型按每块约这么多三角形切：块小、堆小，留在 CPU 缓存里（4800 万面快 1.5 倍）
    double slack = 0.15;        // 倒数第二遍停在目标 ×(1+slack)，最后一遍错开网格收尾
    double keep = 0.25;         // 每一遍最多减到当前面数的这个比例
    double seamShare = 0.15;    // 接缝点最多占这一遍目标顶点数的比例，超了就少切几块
    double borderWeight = 10;   // 开放边界约束
    double groupWeight = 0;     // >0 时保留 polygroup 边界
    double colorWeight = 0.3;   // >0 且有 Polypaint 时，颜色差大的边更晚折叠（颜色边界附近多留面）
    double colorEdge = 0.3;     // >0 时颜色边界两侧的点只能沿边界滑，不能往边界靠或离开（边界保持锐利）
    double maskWeight = 10.0;   // >0 且有 Mask16 时，遮罩区域提高折叠代价并保留遮罩（0 = 忽略并丢弃遮罩）
    double uvWeight = 0.0;      // >0 且有 UV 时，保护 UV 接缝、防 UV 翻转并插值保留 UV（0 = 丢弃 UV）
    double flipCos = 0.2;       // 折叠后三角形法线与原法线夹角余弦的下限
    bool fastExit = false;      // 调用者减完就退出进程：用过的大块内存不在这里释放，留给进程退出时一起回收
                                // （单线程释放几 GB 要 0.5 秒以上，而插件只等 status.txt，不等进程退出）
};

struct PassStat {
    size_t fromTris = 0, goal = 0, parts = 0, seamVerts = 0;
    size_t maxPart = 0, refined = 0;
    int rounds = 0;
    double time = 0, merge = 0, cut = 0, build = 0;
};

struct DecimateStats {
    int gpuCalls = 0;
    std::string gpuStatus = "off";
    double gpuTime = 0;
    double maxTravel = 0;      // 非零 maxError 下，所有存活代表点的位移上界最大值
    double setup = 0;
    std::vector<PassStat> passes;
    int threads = 1;
};

namespace kmd {

using Clock = std::chrono::steady_clock;
inline double secs(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }

// 进度和取消（KMDecimate.exe 的监视线程读写）：gRemoved 是已经删掉的三角形数；
// gCancel 置 true 后各块在下一批折叠后停下，decimate 抛出 Cancelled
inline std::atomic<size_t> gRemoved{0};
inline std::atomic<bool> gCancel{false};
struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("已取消") {}
};

template <class F>
void parallelFor(size_t n, int threads, size_t grain, F&& f) {
    globalPool().run(n, threads, grain, std::forward<F>(f));
}

// 把 [0, n) 切成 nb 段并行处理：f(段号, 起, 止)。段数固定，分段结果和线程调度无关
template <class F>
void parallelBlocks(size_t n, int threads, size_t nb, F&& f) {
    parallelFor(nb, threads, 1, [&](size_t b) { f(b, n * b / nb, n * (b + 1) / nb); });
}

// fastExit 时用：把对象挪到堆上再也不释放，进程退出时由系统一起回收
template <class T>
void keepUntilExit(T&& x) { new std::decay_t<T>(std::move(x)); }

// 按 64 位键的高 32 位（只看低 bits 位）做 LSD 基数排序，稳定
inline void radixHigh(std::vector<uint64_t>& a, std::vector<uint64_t>& tmp, int bits) {
    tmp.resize(a.size());
    for (int shift = 32; shift < 32 + bits; shift += 11) {
        uint32_t cnt[2049] = {};
        for (uint64_t k : a) cnt[((k >> shift) & 2047) + 1]++;
        for (int i = 0; i < 2048; i++) cnt[i + 1] += cnt[i];
        for (uint64_t k : a) tmp[cnt[(k >> shift) & 2047]++] = k;
        a.swap(tmp);
    }
}

// resize 时不清零的分配器：大数组（上亿个元素）随后会被并行写满，先单线程清零一遍纯属浪费
template <class T>
struct NoInit : std::allocator<T> {
    template <class U> struct rebind { using other = NoInit<U>; };
    NoInit() = default;
    template <class U> NoInit(const NoInit<U>&) noexcept {}
    template <class U> void construct(U* p) noexcept { ::new (static_cast<void*>(p)) U; }
    template <class U, class... A> void construct(U* p, A&&... a) { ::new (static_cast<void*>(p)) U(std::forward<A>(a)...); }
};
template <class T> using Buf = std::vector<T, NoInit<T>>;

template <class T, class A>
void parCopy(Buf<T>& dst, const std::vector<T, A>& src, int threads) {
    dst.resize(src.size());
    parallelBlocks(src.size(), threads, size_t(threads) * 4,
                   [&](size_t, size_t b, size_t e) { std::copy(src.begin() + b, src.begin() + e, dst.begin() + b); });
}

// 以顶点自身位置为原点的二次误差矩阵（double 计算、float 存储）：
// 每个顶点只占 40 字节（比全局坐标 double 省一半内存），且因为局部坐标量级为边长而非模型坐标，
// 即使在几千万面或远离原点的模型上也没有大数相消误差。
struct QuadricD;

struct QuadricF {
    float xx, xy, xz, xw, yy, yz, yw, zz, zw, ww;
    inline QuadricD toDouble() const;
    inline QuadricF& operator+=(const QuadricD& o);
};

struct QuadricD {
    double xx = 0, xy = 0, xz = 0, xw = 0, yy = 0, yz = 0, yw = 0, zz = 0, zw = 0, ww = 0;
    // 添加过局部原点（当前顶点）的平面 n·Δ = 0，权重 w
    void addPlane0(double a, double b, double c, double w) {
        xx += w * a * a; xy += w * a * b; xz += w * a * c;
        yy += w * b * b; yz += w * b * c;
        zz += w * c * c;
    }
    // 把原点从 p_old 平移到 p_new（d = p_new - p_old）
    QuadricD shifted(double dx, double dy, double dz) const {
        double ax = xx * dx + xy * dy + xz * dz;
        double ay = xy * dx + yy * dy + yz * dz;
        double az = xz * dx + yz * dy + zz * dz;
        QuadricD r = *this;
        r.xw += ax; r.yw += ay; r.zw += az;
        r.ww += 2.0 * (xw * dx + yw * dy + zw * dz) + (dx * ax + dy * ay + dz * az);
        return r;
    }
    QuadricD& operator+=(const QuadricD& o) {
        double* p = &xx; const double* q = &o.xx;
        for (int i = 0; i < 10; i++) p[i] += q[i];
        return *this;
    }
    QuadricD operator+(const QuadricD& o) const {
        return {xx + o.xx, xy + o.xy, xz + o.xz, xw + o.xw, yy + o.yy,
                yz + o.yz, yw + o.yw, zz + o.zz, zw + o.zw, ww + o.ww};
    }
    QuadricD operator-(const QuadricD& o) const {
        QuadricD r = *this; double* p = &r.xx; const double* q = &o.xx;
        for (int i = 0; i < 10; i++) p[i] -= q[i];
        return r;
    }
    QuadricF toFloat() const {
        return {float(xx), float(xy), float(xz), float(xw), float(yy), float(yz), float(yw), float(zz), float(zw), float(ww)};
    }
    double eval(double x, double y, double z) const {
        return xx * x * x + 2 * xy * x * y + 2 * xz * x * z + 2 * xw * x + yy * y * y + 2 * yz * y * z + 2 * yw * y +
               zz * z * z + 2 * zw * z + ww;
    }
    bool optimum(double& x, double& y, double& z) const {
        double c00 = yy * zz - yz * yz, c01 = xz * yz - xy * zz, c02 = xy * yz - xz * yy;
        double det = xx * c00 + xy * c01 + xz * c02;
        double tr = xx + yy + zz;
        if (!(std::fabs(det) > 1e-10 * tr * tr * tr)) return false;
        double c11 = xx * zz - xz * xz, c12 = xy * xz - xx * yz, c22 = xx * yy - xy * xy;
        double inv = 1 / det;
        x = -(c00 * xw + c01 * yw + c02 * zw) * inv;
        y = -(c01 * xw + c11 * yw + c12 * zw) * inv;
        z = -(c02 * xw + c12 * yw + c22 * zw) * inv;
        return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
    }
};

inline QuadricD QuadricF::toDouble() const {
    return {xx, xy, xz, xw, yy, yz, yw, zz, zw, ww};
}

inline QuadricF& QuadricF::operator+=(const QuadricD& o) {
    *this = (toDouble() + o).toFloat();
    return *this;
}

using Quadric = QuadricF;

enum : uint8_t { LOCKED = 1, BORDER = 2, DEAD = 4, PERMLOCK = 8, UVSEAM = 16, UVPIN = 32, PARTSEAM = 64 };

// 单个分块内顶点的热数据：打包成正好 64 字节（1 条 CPU 缓存行），消除折叠循环中 5 个分离数组的缓存缺失
struct alignas(64) PartVert {
    QuadricF q;      // 40 B
    float p[3];      // 12 B
    uint32_t stamp;  // 4 B
    uint32_t gid;    // 4 B
    uint16_t mask;   // 2 B（ZBrush Mask16，65535 = 无遮罩，0 = 完全遮罩）
    uint8_t fl;      // 1 B
    uint8_t pad;     // 1 B
};
static_assert(sizeof(PartVert) == 64, "PartVert should fit in one 64B cache line");

// 一遍处理用的全局网格（只含存活的顶点和三角形）
struct Ctx {
    Buf<double> travel;       // 选用位移限制才分配，跨遍保存每个代表点的最大累计路程
    Buf<float> P;
    Buf<Quadric> Q;
    Buf<uint16_t> Col;  // 4 × nv（8.8 定点，0..65280，比 float[4] 省一半内存），可空
    Buf<uint16_t> M;    // nv（ZBrush Mask16），可空
    Buf<float> UV;      // 6 × nt（逐三角形 3 角 u,v），可空
    Buf<uint8_t> fl;    // BORDER / PERMLOCK / UVSEAM / UVPIN
    Buf<uint32_t> T;
    Buf<uint16_t> G;
    size_t nv() const { return P.size() / 3; }
    size_t nt() const { return T.size() / 3; }
};

inline bool uvSame(const float* a, const float* b, float eps = 1e-5f) {
    return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps;
}

// 两端版本只增不减；每次成功折叠恰有一个顶点版本 +1，折叠次数 < 块内顶点数。
// 故版本和不会回绕，且与分别比较两个版本等价。每条候选边节省 4 字节。
struct HeapE { float cost; uint32_t a, b, stampSum; };
static_assert(sizeof(HeapE) == 16);
// 4 叉最小堆：比 std 的二叉堆浅一半，4 个孩子挨着放，弹出时少一半缓存缺失
inline void heapDown(std::vector<HeapE>& h, size_t i) {
    size_t n = h.size();
    HeapE x = h[i];
    for (;;) {
        size_t c = i * 4 + 1;
        if (c >= n) break;
        // 完整的四个子节点分两对并行比较。相同代价仍取最左边的候选。
        size_t m = c;
        if (c + 3 < n) {
            size_t left = h[c + 1].cost < h[c].cost ? c + 1 : c;
            size_t right = h[c + 3].cost < h[c + 2].cost ? c + 3 : c + 2;
            m = h[right].cost < h[left].cost ? right : left;
        } else {
            for (size_t j = c + 1; j < n; j++) if (h[j].cost < h[m].cost) m = j;
        }
        if (!(h[m].cost < x.cost)) break;
        h[i] = h[m];
        i = m;
    }
    h[i] = x;
}
inline void heapPush(std::vector<HeapE>& h, const HeapE& x) {
    size_t i = h.size();
    h.push_back(x);
    while (i > 0) {
        size_t p = (i - 1) / 4;
        if (!(x.cost < h[p].cost)) break;
        h[i] = h[p];
        i = p;
    }
    h[i] = x;
}
inline void heapPop(std::vector<HeapE>& h) {
    h.front() = h.back();
    h.pop_back();
    if (!h.empty()) heapDown(h, 0);
}
inline void heapMake(std::vector<HeapE>& h) {
    for (size_t i = h.size() / 4 + 1; i-- > 0;) if (i < h.size()) heapDown(h, i);
}

struct Part {
    bool replaying = false; // 渐进 LOD 缓存回放时，下一条边已确定，不构建候选堆
    std::vector<double> travel;
    const DecimateOptions* opt = nullptr;
    bool hasCol = false;
    bool hasMask = false;
    bool hasUV = false;
    std::vector<PartVert> V;
    std::vector<uint16_t> col;  // 4 × nv（8.8 定点），仅在 hasCol 时非空
    std::vector<float> uv;      // 6 × m（逐三角形 3 角 u,v），仅在 hasUV 时非空
    std::vector<uint8_t> tdead;
    std::vector<uint32_t> tri, aS, aN, aC, pool;
    std::vector<uint16_t> grp;
    // 堆里只放这一轮会处理的边（代价 ≤ tauCur），其余放在不排序的 over 里，每轮开始时扫一遍：
    // 过期和已删顶点的条目直接扔掉，够便宜的进堆。
    std::vector<HeapE> heap, over;
    double tauCur = -1;
    size_t alive = 0;

    bool valid(const HeapE& e) const {
        const PartVert& va = V[e.a];
        const PartVert& vb = V[e.b];
        return !((va.fl | vb.fl) & DEAD) && va.stamp + vb.stamp == e.stampSum;
    }
    void push(const HeapE& e) {
        if (e.cost <= tauCur) heapPush(heap, e);
        else {
            if (over.size() == over.capacity() && over.size() >= 1024) {
                // 高细节块经常只差几条边就要扩容一倍。先回收已经失效的边，不改变有效边顺序。
                std::erase_if(over, [&](const HeapE& old) { return !valid(old); });
                if (over.size() > over.capacity() * 7 / 8)
                    over.reserve(over.capacity() + over.capacity() / 4);
            }
            over.push_back(e);
        }
    }
    std::vector<uint32_t> Nu, tmp;
    std::vector<uint32_t> mark;  // nbrsOf / 连接条件用的访问标记，值是 gen
    uint32_t gen = 0;

    uint32_t nextMark(uint32_t count = 1) {
        if (gen > UINT32_MAX - count) {
            std::fill(mark.begin(), mark.end(), 0);
            gen = 0;
        }
        gen += count;
        return gen - count + 1;
    }

    void build(const Ctx& g, const uint32_t* tids, size_t m, const Buf<uint8_t>& seam, std::vector<uint64_t>& rk, std::vector<uint64_t>& rk2) {
        hasCol = !g.Col.empty();
        hasMask = !g.M.empty();
        hasUV = !g.UV.empty();
        // 局部编号：(全局号, 角号) 按全局号基数排序，一遍扫出不重复的顶点，局部号按全局号从小到大。
        // rk / rk2 由工作线程复用，build 结束即释放，不再常驻在每个 Part 里（大模型可省约 2.5 GiB）
        rk.resize(m * 3);
        for (size_t i = 0; i < m; i++)
            for (int k = 0; k < 3; k++) rk[i * 3 + k] = uint64_t(g.T[size_t(tids[i]) * 3 + k]) << 32 | uint32_t(i * 3 + k);
        int bits = 1;
        while ((size_t(1) << bits) < g.nv()) bits++;
        radixHigh(rk, rk2, bits);
        // 稳定基数排序保留了同一顶点下的原始角顺序。直接生成面邻接，
        // 不再按三角形编号重复散写计数、填表。每点仍预留两个空位。
        size_t n = !rk.empty();
        for (size_t i = 1; i < rk.size(); ++i) n += (rk[i] >> 32) != (rk[i-1] >> 32);
        if (rk.size() + n * 2 > UINT32_MAX) throw std::runtime_error("块内邻接表超出 32 位索引范围");
        V.resize(n);
        tri.resize(rk.size());
        aS.resize(n); aN.resize(n); aC.resize(n);
        pool.resize(rk.size() + n * 2);
        size_t corner = 0;
        for (size_t i = 0; i < n; ++i) {
            const uint32_t gid = uint32_t(rk[corner] >> 32);
            V[i].gid = gid;
            size_t first = corner;
            aS[i] = uint32_t(first + i * 2);
            do {
                uint32_t k = uint32_t(rk[corner]);
                tri[k] = uint32_t(i);
                pool[corner + i * 2] = k / 3;
                ++corner;
            } while (corner < rk.size() && (rk[corner] >> 32) == gid);
            aN[i] = uint32_t(corner - first);
            aC[i] = aN[i] + 2;
        }
        mark.assign(n, 0); gen = 0;
        if (!g.travel.empty()) travel.resize(n); else travel.clear();
        if (hasCol) col.resize(n * 4); else col.clear();
        for (size_t i = 0; i < n; i++) {
            PartVert& pv = V[i];
            uint32_t v = pv.gid;
            if (!travel.empty()) travel[i] = g.travel[v];
            memcpy(pv.p, &g.P[size_t(v) * 3], 12);
            pv.q = g.Q[v];
            pv.stamp = 0;
            pv.mask = hasMask ? g.M[v] : 65535;
            pv.fl = (g.fl[v] & (BORDER | PERMLOCK | UVSEAM | UVPIN)) | ((g.fl[v] & PERMLOCK) ? LOCKED : 0) | (seam[v] ? PARTSEAM : 0);
            if (hasCol) memcpy(&col[i * 4], &g.Col[size_t(v) * 4], 8);
        }
        if (hasUV) {
            uv.resize(m * 6);
            for (size_t i = 0; i < m; i++) memcpy(&uv[i * 6], &g.UV[size_t(tids[i]) * 6], 24);
        } else {
            uv.clear();
        }
        if (!g.G.empty()) { grp.resize(m); for (size_t i = 0; i < m; i++) grp[i] = g.G[tids[i]]; } else grp.clear();
        tdead.assign(m, 0);
        alive = m;
    }

    // 在释放全局网格之后再分配候选边，避免两组大数组同时驻留。
    void buildEdges() {
        size_t n = V.size();
        // 初始边：此时 tdead 全为 0，直接读 pool 切片去重邻点，省掉 1700 万次 trisOf 拷贝
        heap.clear();
        over.clear();
        over.reserve(n * 3);
        heap.reserve(n / 2);
        tauCur = -1;
        for (uint32_t a = 0; a < n; a++) {
            if (V[a].fl & PARTSEAM) continue;
            const uint32_t* L = &pool[aS[a]];
            uint32_t deg = aN[a];
            uint32_t g0 = nextMark();
            for (uint32_t i = 0; i < deg; i++) {
                uint32_t t = L[i];
                for (int k = 0; k < 3; k++) {
                    uint32_t b = tri[t * 3 + k];
                    // 仅在编号小的端点枚举一次，保持三角形首次出现顺序。
                    if (b <= a || mark[b] == g0) continue;
                    mark[b] = g0;
                    uint32_t u, v; double x[3], c;
                    if (plan<true, false>(a, b, u, v, x, c)) over.push_back({float(c), a, b, 0});
                }
            }
        }
    }

    // u 和 v 使用 pool 中互不相交的切片，只在 setAdj 扩容前读取。
    std::span<const uint32_t> trisOf(uint32_t v) {
        uint32_t* L = &pool[aS[v]];
        uint32_t n = aN[v], w = 0;
        for (uint32_t i = 0; i < n; i++) if (!tdead[L[i]]) L[w++] = L[i];
        aN[v] = w;
        return {L, w};
    }

    // v 的邻点（不重复），T 是 v 现在的三角形（trisOf 的结果）。用 mark 去重，不排序
    void nbrsOf(uint32_t v, const std::vector<uint32_t>& T, std::vector<uint32_t>& out) {
        out.clear();
        uint32_t g = nextMark();
        for (uint32_t t : T)
            for (int k = 0; k < 3; k++) {
                uint32_t w = tri[t * 3 + k];
                if (w != v && mark[w] != g) { mark[w] = g; out.push_back(w); }
            }
    }

    void setAdj(uint32_t v, const std::vector<uint32_t>& L) {
        if (L.size() > aC[v]) {
            if (L.size() > (UINT32_MAX - pool.size()) / 2)
                throw std::runtime_error("块内邻接表超出 32 位索引范围");
            aS[v] = uint32_t(pool.size());
            aC[v] = uint32_t(L.size() * 2);
            pool.resize(pool.size() + aC[v]);
        }
        std::copy(L.begin(), L.end(), pool.begin() + aS[v]);
        aN[v] = uint32_t(L.size());
    }

    // 决定谁留下、新位置在哪、代价多少（以 pu 为局部原点求解）
    // 入队只需代价，出队只需新位置。两个路径共用完全相同的求解与约束检查。
    template<bool needCost = true, bool needPoint = true>
    bool plan(uint32_t a, uint32_t b, uint32_t& u, uint32_t& v, double x[3], double& cost) const {
        uint8_t fa = V[a].fl, fb = V[b].fl;
        bool la = (fa & (LOCKED | UVPIN)) != 0, lb = (fb & (LOCKED | UVPIN)) != 0;
        if (la && lb) return false;
        // 接缝两侧各自只看到部分邻域。禁止在这一遍折向接缝，下一遍错开网格再处理。
        if ((fa | fb) & PARTSEAM) return false;
        u = a; v = b;
        if (fa | fb) {
            if (((fa | fb) & LOCKED) && (!travel.empty() || opt->preset == 2)) return false;
            if (lb) std::swap(u, v);
            else if (!la) {
                int pa = (fa & BORDER) ? 2 : (fa & UVSEAM) ? 1 : 0;
                int pb = (fb & BORDER) ? 2 : (fb & UVSEAM) ? 1 : 0;
                if (pb > pa) std::swap(u, v);
            }
            if ((V[v].fl & BORDER) && !(V[u].fl & BORDER)) return false;
            if ((V[v].fl & UVSEAM) && !(V[u].fl & UVSEAM)) return false;
        }
        const PartVert& vu = V[u];
        const PartVert& vv = V[v];
        const float* pu = vu.p;
        const float* pv = vv.p;
        double e[3] = {double(pv[0]) - pu[0], double(pv[1]) - pu[1], double(pv[2]) - pu[2]};
        double L2 = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
        QuadricD q = vu.q.toDouble() + vv.q.toDouble().shifted(-e[0], -e[1], -e[2]);
        double dc = 0;  // 两端颜色差²（0–255 单位）
        if (hasCol && opt->colorWeight > 0) {
            const uint16_t* cu = &col[size_t(u) * 4];
            const uint16_t* cv = &col[size_t(v) * 4];
            if (memcmp(cu, cv, 8) != 0) for (int j = 0; j < 3; j++) {
                double d = (double(cu[j]) - double(cv[j])) * (1.0 / 256.0);
                dc += d * d;
            }
        }
        double dx[3] = {0, 0, 0};  // 相对 pu 的位移
        bool fixU = (vu.fl & (LOCKED | UVPIN)) != 0 || ((vu.fl & UVSEAM) && !(vv.fl & UVSEAM));
        if (fixU) {
            // 锁定点 / UV 交汇点 / 内部点并向 UV 接缝：保留在 pu 原位，防止另一侧 UV 岛拉伸
        } else if (dc > 32.0 * 32.0) {
            // 跨颜色边界：只能落在某个端点上，并带走它的颜色，不在中间新造混色点
            if (q.eval(e[0], e[1], e[2]) < q.ww) { dx[0] = e[0]; dx[1] = e[1]; dx[2] = e[2]; }
        } else {
            double m[3] = {e[0] * 0.5, e[1] * 0.5, e[2] * 0.5};
            bool ok = q.optimum(dx[0], dx[1], dx[2]);
            if (ok) {
                double d[3] = {dx[0] - m[0], dx[1] - m[1], dx[2] - m[2]};
                ok = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= L2;
            }
            if (!ok) {  // 退回到沿边找最小值
                double f0 = q.ww, f1 = q.eval(e[0], e[1], e[2]), fh = q.eval(m[0], m[1], m[2]);
                double A = 2 * f1 + 2 * f0 - 4 * fh, B = f1 - f0 - A;
                double t = A > 0 ? std::clamp(-B / (2 * A), 0.0, 1.0) : (f0 <= f1 ? 0.0 : 1.0);
                dx[0] = t * e[0]; dx[1] = t * e[1]; dx[2] = t * e[2];
            }
        }
        if (!travel.empty()) {
            // 合并球半径 R = max(Ru + |x-u|, Rv + |x-v|)。若原最优点越界，
            // 在允许插值时改试使两端累计位移相等的边上位置，平面网格也能充分减面。
            const double ru = opt->maxError - travel[u], rv = opt->maxError - travel[v];
            if (L2 > (ru + rv) * (ru + rv)) return false;
            auto len2 = [](double a, double b, double c) { return a*a + b*b + c*c; };
            if (len2(dx[0], dx[1], dx[2]) > ru * ru ||
                len2(dx[0]-e[0], dx[1]-e[1], dx[2]-e[2]) > rv * rv) {
                if (fixU || dc > 32.0 * 32.0 || L2 == 0) return false;
                const double w = std::clamp(0.5 + 0.5 * (ru - rv) / std::sqrt(L2), 0.0, 1.0);
                for (int j = 0; j < 3; j++) dx[j] = w * e[j];
            }
        }
        if constexpr (needPoint) {
            x[0] = pu[0] + dx[0]; x[1] = pu[1] + dx[1]; x[2] = pu[2] + dx[2];
            // 拓扑和距离检查须使用真正写回网格的 float32 坐标。
            if (!travel.empty() || opt->preset == 2) for (int j = 0; j < 3; j++) x[j] = float(x[j]);
        }
        if constexpr (!needCost) return true;
        cost = std::max(0.0, q.eval(dx[0], dx[1], dx[2]));
        if (dc > 0) {
            // 颜色代价 = 权重 × 颜色差² × 边长⁴：和几何代价（面积 × 距离²）同量纲
            cost += opt->colorWeight * dc / (255.0 * 255.0) * L2 * L2;
        }
        if (hasMask && (vu.mask & vv.mask) != 65535 && opt->maskWeight > 0) {
            // ZBrush Mask16：65535 = 无遮罩，0 = 完全遮罩；遮罩越深代价越高（与几何代价同量纲 L⁴）
            double mu = double(65535 - vu.mask) * (1.0 / 65535.0);
            double mv = double(65535 - vv.mask) * (1.0 / 65535.0);
            double m = std::max(mu, mv);
            if (m > 0) {
                double m2 = m * m;
                cost = cost * (1.0 + opt->maskWeight * m2 * 10.0) + opt->maskWeight * 0.1 * m2 * L2 * L2;
            }
        }
        return true;
    }

    bool flipOk(uint32_t t, uint32_t mv, const double x[3]) const {
        // 两次叉积沿用相同的角顺序和 double 运算，不构造两个临时三角形。
        const uint32_t* ids = tri.data() + size_t(t) * 3;
        const float *p0 = V[ids[0]].p, *p1 = V[ids[1]].p, *p2 = V[ids[2]].p;
        auto nrm = [](const auto* origin, const auto* u, const auto* v, double n[3]) {
            double a[3] = {double(u[0]) - origin[0], double(u[1]) - origin[1], double(u[2]) - origin[2]};
            double b[3] = {double(v[0]) - origin[0], double(v[1]) - origin[1], double(v[2]) - origin[2]};
            n[0] = a[1] * b[2] - a[2] * b[1]; n[1] = a[2] * b[0] - a[0] * b[2]; n[2] = a[0] * b[1] - a[1] * b[0];
        };
        double n0[3], n1[3];
        nrm(p0, p1, p2, n0);
        if (ids[0] == mv) nrm(x, p1, p2, n1);
        else if (ids[1] == mv) nrm(p0, x, p2, n1);
        else nrm(p0, p1, x, n1);
        double l0_2 = n0[0] * n0[0] + n0[1] * n0[1] + n0[2] * n0[2];
        double l1_2 = n1[0] * n1[0] + n1[1] * n1[1] + n1[2] * n1[2];
        if (l0_2 == 0) return true;
        if (l1_2 == 0) return false;
        double dot = n0[0] * n1[0] + n0[1] * n1[1] + n0[2] * n1[2];
        double c = opt->preset == 2 ? std::max(0.8, opt->flipCos) : opt->flipCos;
        if (c >= 0) return dot > 0 && dot * dot > (c * c) * l0_2 * l1_2;
        if (dot >= 0) return true;
        return dot * dot < (c * c) * l0_2 * l1_2;
    }

    int cornerOf(uint32_t t, uint32_t v) const {
        if (tri[t * 3] == v) return 0;
        if (tri[t * 3 + 1] == v) return 1;
        return 2;
    }

    bool uvFlipOk(uint32_t t, int mvCorner, const float newUV[2]) const {
        const float* p = &uv[size_t(t) * 6];
        double a0[2] = {p[0], p[1]}, a1[2] = {p[2], p[3]}, a2[2] = {p[4], p[5]};
        double b0[2] = {p[0], p[1]}, b1[2] = {p[2], p[3]}, b2[2] = {p[4], p[5]};
        if (mvCorner == 0) { b0[0] = newUV[0]; b0[1] = newUV[1]; }
        else if (mvCorner == 1) { b1[0] = newUV[0]; b1[1] = newUV[1]; }
        else { b2[0] = newUV[0]; b2[1] = newUV[1]; }
        double area0 = (a1[0] - a0[0]) * (a2[1] - a0[1]) - (a1[1] - a0[1]) * (a2[0] - a0[0]);
        double area1 = (b1[0] - b0[0]) * (b2[1] - b0[1]) - (b1[1] - b0[1]) * (b2[0] - b0[0]);
        if (std::fabs(area0) <= 1e-12) return true;
        return area0 * area1 > 0.0;
    }

    bool has(uint32_t t, uint32_t v) const {
        const uint32_t* p = tri.data() + size_t(t) * 3;
        return (p[0] == v) | (p[1] == v) | (p[2] == v);
    }

    // 只数公共邻点不能拦住四面体折成两张重合面。检查公共边，并防止孤立三角形、
    // 耳部顶点等在删除共有面时失去最后一个代表点。
    bool preservesLinks(uint32_t u, uint32_t v, const uint32_t sh[2], int shared,
                        std::span<const uint32_t> Tu, std::span<const uint32_t> Tv) const {
        if (Tu.size() + Tv.size() == size_t(shared * 2)) return false;
        uint32_t opp[2];
        for (int i = 0; i < shared; i++) {
            uint32_t w = UINT32_MAX;
            for (int j = 0; j < 3; j++) {
                uint32_t a = tri[sh[i] * 3 + j];
                if (a != u && a != v) w = a;
            }
            if (w == UINT32_MAX) return false;
            opp[i] = w;
            bool survives = false;
            for (size_t k = 0; k < aN[w]; k++) {
                uint32_t t = pool[aS[w] + k];
                if (!tdead[t] && t != sh[0] && (shared == 1 || t != sh[1])) { survives = true; break; }
            }
            if (!survives) return false;
        }
        if (shared == 1) return true;
        auto containsEdge = [&](std::span<const uint32_t> faces) {
            for (uint32_t t : faces) if (has(t, opp[0]) && has(t, opp[1])) return true;
            return false;
        };
        return opp[0] != opp[1] && !(containsEdge(Tu) && containsEdge(Tv));
    }

    // 把 v 并进 u，u 移到 x。返回删掉的三角形数（0 = 拒绝）
    int collapse(uint32_t u, uint32_t v, const double x[3], std::atomic<int64_t>* exact) {
        auto Tu = trisOf(u);
        auto Tv = trisOf(v);
        int shared = 0;
        uint32_t sh[2] = {};
        for (uint32_t t : Tv) if (has(t, u)) { if (shared < 2) sh[shared] = t; shared++; }
        if (shared == 0 || shared > 2) return 0;
        if ((V[u].fl & BORDER) && (V[v].fl & BORDER) && shared == 2) return 0;
        // 连接条件：u、v 的公共邻点数必须等于共有三角形数。先标出 u 的邻点，再数 v 的邻点里有几个被标过
        // 此处只需数交集，无需生成邻点列表。连续预留两个不同的标记。
        uint32_t gu = nextMark(2), gv = gu + 1;
        for (uint32_t t : Tu)
            for (int k = 0; k < 3; ++k) mark[tri[t * 3 + k]] = gu;
        mark[u] = mark[v] = gv;
        int common = 0;
        for (uint32_t t : Tv)
            for (int k = 0; k < 3; k++) {
                uint32_t w = tri[t * 3 + k];
                common += mark[w] == gu;
                mark[w] = gv;
            }
        if (common != shared) return 0;
        if (!preservesLinks(u, v, sh, shared, Tu, Tv)) return 0;
        double bound = 0;
        if (!travel.empty()) {
            auto moved = [&](uint32_t i) {
                const float* p = V[i].p;
                double a = x[0] - p[0], b = x[1] - p[1], c = x[2] - p[2];
                return travel[i] + std::sqrt(a*a + b*b + c*c);
            };
            bound = std::max(moved(u), moved(v));
            if (!(bound <= opt->maxError)) return 0;
        }
        auto removedFace = [&](uint32_t t) { return t == sh[0] || (shared == 2 && t == sh[1]); };
        for (uint32_t t : Tv) if (!removedFace(t) && !flipOk(t, v, x)) return 0;
        for (uint32_t t : Tu) if (!removedFace(t) && !flipOk(t, u, x)) return 0;

        PartVert& vu = V[u];
        PartVert& vv = V[v];
        double pu0 = vu.p[0], pu1 = vu.p[1], pu2 = vu.p[2];
        double pv0 = vv.p[0], pv1 = vv.p[1], pv2 = vv.p[2];
        double e[3] = {pv0 - pu0, pv1 - pu1, pv2 - pu2};
        double L2 = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
        double s = L2 > 0 ? std::clamp(((x[0] - pu0) * e[0] + (x[1] - pu1) * e[1] + (x[2] - pu2) * e[2]) / L2, 0.0, 1.0) : 0.0;

        // UV 接缝完整性与防 UV 翻转检查（在真正修改网格前全部校验完毕）
        float shU[2][2], shV[2][2], newUV[2][2];
        auto matchChart = [&](const float* p, const float ref[2][2]) -> int {
            int best = -1;
            float bestD = 1e-3f * 1e-3f;
            for (int c = 0; c < shared; c++) {
                float du = p[0] - ref[c][0], dv = p[1] - ref[c][1];
                float d2 = du * du + dv * dv;
                if (d2 <= bestD) { bestD = d2; best = c; }
            }
            return best;
        };
        if (hasUV) {
            for (int c = 0; c < shared; c++) {
                int ku = cornerOf(sh[c], u), kv = cornerOf(sh[c], v);
                shU[c][0] = uv[size_t(sh[c]) * 6 + ku * 2];     shU[c][1] = uv[size_t(sh[c]) * 6 + ku * 2 + 1];
                shV[c][0] = uv[size_t(sh[c]) * 6 + kv * 2];     shV[c][1] = uv[size_t(sh[c]) * 6 + kv * 2 + 1];
                newUV[c][0] = float(shU[c][0] * (1.0 - s) + shV[c][0] * s);
                newUV[c][1] = float(shU[c][1] * (1.0 - s) + shV[c][1] * s);
            }
            // 两端都是 UV 接缝点，但这条边本身不是接缝边（两侧 UV 相同）→ 禁止把两条不同接缝捏在一起
            if ((vu.fl & UVSEAM) && (vv.fl & UVSEAM) && shared == 2 && uvSame(shU[0], shU[1]) && uvSame(shV[0], shV[1])) return 0;
            for (uint32_t t : Tv) {
                if (has(t, u)) continue;
                int kv = cornerOf(t, v);
                int c = matchChart(&uv[size_t(t) * 6 + kv * 2], shV);
                if (c < 0 || !uvFlipOk(t, kv, newUV[c])) return 0;
            }
            for (uint32_t t : Tu) {
                if (has(t, v)) continue;
                int ku = cornerOf(t, u);
                int c = matchChart(&uv[size_t(t) * 6 + ku * 2], shU);
                if (c >= 0) {
                    if (!uvFlipOk(t, ku, newUV[c])) return 0;
                } else if (s > 1e-6) {
                    return 0;  // 另一张 UV 岛上的三角形在 u 移动时无法同步插值
                }
            }
        }

        // 最后一遍在所有检查通过后才领面数额度，一次折叠最多越过目标 1 面。
        if (exact && exact->fetch_sub(shared, std::memory_order_relaxed) <= 0) return -1;
        // 生效
        if (!travel.empty()) travel[u] = bound;
        if (hasCol && memcmp(&col[size_t(u) * 4], &col[size_t(v) * 4], 8) != 0) {
            for (int j = 0; j < 4; j++)
                col[size_t(u) * 4 + j] = uint16_t(std::clamp(int(std::lround(col[size_t(u) * 4 + j] * (1.0 - s) + col[size_t(v) * 4 + j] * s)), 0, 65280));
        }
        if (hasMask && vu.mask != vv.mask) {
            vu.mask = uint16_t(std::clamp(int(std::lround(vu.mask * (1.0 - s) + vv.mask * s)), 0, 65535));
        }
        tmp.clear();
        for (uint32_t t : Tv) {
            if (removedFace(t)) { tdead[t] = 1; continue; }
            int kv = cornerOf(t, v);
            tri[t * 3 + kv] = u;
            if (hasUV) {
                int c = matchChart(&uv[size_t(t) * 6 + kv * 2], shV);
                uv[size_t(t) * 6 + kv * 2] = newUV[c][0];
                uv[size_t(t) * 6 + kv * 2 + 1] = newUV[c][1];
            }
            tmp.push_back(t);
        }
        for (uint32_t t : Tu) {
            if (tdead[t]) continue;
            if (hasUV) {
                int ku = cornerOf(t, u);
                int c = matchChart(&uv[size_t(t) * 6 + ku * 2], shU);
                if (c >= 0) {
                    uv[size_t(t) * 6 + ku * 2] = newUV[c][0];
                    uv[size_t(t) * 6 + ku * 2 + 1] = newUV[c][1];
                }
            }
            tmp.push_back(t);
        }
        setAdj(u, tmp);  // 可能重新分配 pool，后面不能再用 Tu / Tv。
        aN[v] = 0;
        float nx = float(x[0]), ny = float(x[1]), nz = float(x[2]);
        QuadricD qNew = vu.q.toDouble().shifted(double(nx) - pu0, double(ny) - pu1, double(nz) - pu2) +
                        vv.q.toDouble().shifted(double(nx) - pv0, double(ny) - pv1, double(nz) - pv2);
        vu.p[0] = nx; vu.p[1] = ny; vu.p[2] = nz;
        vu.q = qNew.toFloat();
        vu.fl |= vv.fl & (BORDER | UVSEAM | UVPIN);
        vv.fl |= DEAD;
        vu.stamp++;
        alive -= shared;
        if (replaying) return shared;
        nbrsOf(u, tmp, Nu);  // tmp 正好是 u 现在的三角形
        for (uint32_t w : Nu) {
            uint32_t a, b; double y[3], c;
            if (plan<true, false>(u, w, a, b, y, c)) {
                push({float(c), u, w, vu.stamp + V[w].stamp});
            }
        }
        return shared;
    }

    // 折叠所有代价 ≤ tau 的边，直到全局预算用完。返回删掉的三角形数。
    size_t run(double tau, std::atomic<int64_t>& budget, int batch) {
        size_t removed = 0;
        int64_t pending = 0;
        bool stop = budget.load(std::memory_order_relaxed) <= 0;
        if (tau > tauCur) {
            // 新一轮：over 里过期的扔掉，够便宜的进堆（τ 只升不降，堆里剩下的仍然 ≤ τ）
            bool initial = tauCur < 0;
            tauCur = tau;
            size_t w = 0, h0 = heap.size();
            for (const HeapE& e : over) {
                if (!initial && !valid(e)) continue;
                if (e.cost <= tauCur) heap.push_back(e);
                else over[w++] = e;
            }
            over.resize(w);
            if (heap.size() > h0) heapMake(heap);
        }
        while (!stop && !heap.empty()) {
            if (heap.front().cost > tau) break;
            HeapE e = heap.front();
            heapPop(heap);
            if (!valid(e)) continue;
            uint32_t u, v; double x[3], c;
            if (!plan<false, true>(e.a, e.b, u, v, x, c)) continue;
            int r = collapse(u, v, x, batch == 0 ? &budget : nullptr);
            if (r < 0) break;
            if (!r) continue;
            removed += r;
            pending += r;
            if (pending >= (batch ? batch : 128)) {
                if (batch) stop = budget.fetch_sub(pending, std::memory_order_relaxed) - pending <= 0;
                gRemoved.fetch_add(pending, std::memory_order_relaxed);
                stop = stop || gCancel.load(std::memory_order_relaxed);
                pending = 0;
            }
        }
        if (pending) {
            if (batch) budget.fetch_sub(pending, std::memory_order_relaxed);
            gRemoved.fetch_add(pending, std::memory_order_relaxed);
        }
        if (heap.size() > 4 * (alive * 3 / 2) + 1024) {  // 过期条目太多时清理
            std::erase_if(heap, [&](const HeapE& h) { return !valid(h); });
            heapMake(heap);
        }
        return removed;
    }
};

// 复用顶点-面索引遍历连通分量。只保存宽度优先搜索的前沿和头 64 个顶点，
// 避免按模型总顶点数再分配一份并查集。单独的小模型仍可减面。
inline void lockSmallParts(Ctx& g, const std::vector<uint32_t>& start, const Buf<uint32_t>& list) {
    constexpr uint8_t seen = 128;
    std::deque<uint32_t> todo;
    uint32_t small[64];
    size_t used = 0;
    for (size_t v = 0; v < g.nv(); v++) used += start[v + 1] != start[v];
    for (size_t v = 0; v < g.nv(); v++) {
        if ((g.fl[v] & seen) || start[v + 1] == start[v]) continue;
        size_t count = 0;
        g.fl[v] |= seen;
        todo.push_back(uint32_t(v));
        while (!todo.empty()) {
            if ((count & 65535) == 0 && gCancel.load(std::memory_order_relaxed)) throw Cancelled();
            uint32_t u = todo.front();
            todo.pop_front();
            if (count < 64) small[count] = u;
            count++;
            for (size_t i = start[u]; i < start[u + 1]; i++) {
                for (int j = 0; j < 3; j++) {
                    uint32_t w = g.T[size_t(list[i]) * 3 + j];
                    if (g.fl[w] & seen) continue;
                    g.fl[w] |= seen;
                    todo.push_back(w);
                }
            }
        }
        if (count <= 64 && count < used)
            for (size_t i = 0; i < count; i++) g.fl[small[i]] |= PERMLOCK;
    }
    for (auto& f : g.fl) f &= ~seen;
}

template <class MeshRef>
inline Ctx makeCtxImpl(MeshRef&& m, const DecimateOptions& o, int threads) {
    constexpr bool consume = !std::is_const_v<std::remove_reference_t<MeshRef>>;
    Ctx g;
    size_t nv = m.nv(), nt = m.nt();
    if (o.sides && o.sides->size() != nt) throw std::runtime_error("轮廓数据与网格不符");
    if (o.protectedVertices && o.protectedVertices->size() != nv)
        throw std::runtime_error("保护点数量与网格不符");
    parCopy(g.P, m.P, threads);
    if constexpr (consume) { std::vector<float>().swap(m.P); }
    parCopy(g.T, m.T, threads);
    if constexpr (consume) { std::vector<uint32_t>().swap(m.T); }
    parCopy(g.G, m.G, threads);
    if constexpr (consume) { std::vector<uint16_t>().swap(m.G); }
    if (!m.C.empty()) {
        g.Col.resize(nv * 4);
        parallelFor(nv, threads, 65536, [&](size_t i) {
            uint32_t c = m.C[i];
            g.Col[i * 4] = uint16_t((c >> 16 & 255) << 8);
            g.Col[i * 4 + 1] = uint16_t((c >> 8 & 255) << 8);
            g.Col[i * 4 + 2] = uint16_t((c & 255) << 8);
            g.Col[i * 4 + 3] = uint16_t((c >> 24) << 8);
        });
        if constexpr (consume) { std::vector<uint32_t>().swap(m.C); }
    }
    if (o.maskWeight > 0 && m.M.size() == nv) {
        parCopy(g.M, m.M, threads);
    }
    if constexpr (consume) { std::vector<uint16_t>().swap(m.M); }
    if (o.uvWeight > 0 && m.UV.size() == nt * 6) {
        parCopy(g.UV, m.UV, threads);
    }
    if constexpr (consume) { std::vector<float>().swap(m.UV); }
    // 顶点 → 三角形（CSR）：并行计数、并行填（原子加），再把每个顶点的列表排序，顺序和串行填的一样
    std::vector<uint32_t> start(nv + 1, 0);
    Buf<uint32_t> list(nt * 3);
    parallelFor(nt * 3, threads, 65536, [&](size_t i) { std::atomic_ref<uint32_t>(start[g.T[i] + 1]).fetch_add(1, std::memory_order_relaxed); });
    for (size_t i = 0; i < nv; i++) start[i + 1] += start[i];
    {
        Buf<uint32_t> fill(nv);
        parallelFor(nv, threads, 65536, [&](size_t v) { fill[v] = start[v]; });
        parallelFor(nt * 3, threads, 65536, [&](size_t i) {
            list[std::atomic_ref<uint32_t>(fill[g.T[i]]).fetch_add(1, std::memory_order_relaxed)] = uint32_t(i / 3);
        });
        parallelFor(nv, threads, 4096, [&](size_t v) { std::sort(list.begin() + start[v], list.begin() + start[v + 1]); });
    }
    g.Q.resize(nv);   // 下面的并行循环会写满
    g.fl.resize(nv);
    if (o.maxError > 0) g.travel.assign(nv, 0);
    const int features = o.features();
    bool groups = o.groupWeight > 0 && !g.G.empty();
    bool colorEdge = o.colorEdge > 0 && !g.Col.empty();
    bool hasUV = !g.UV.empty();
    parallelFor(nv, threads, 4096, [&](size_t v) {
        QuadricD q{};
        struct E { uint32_t w, t; };
        E es[64];
        std::vector<E> big;
        E* ep = es;
        size_t ne = 0, deg = start[v + 1] - start[v];
        if (deg * 2 > 64) { big.resize(deg * 2); ep = big.data(); }
        const float* P = g.P.data();
        auto tnorm = [&](uint32_t t, double n[3]) {
            const float* a = P + size_t(g.T[t * 3]) * 3;
            const float* b = P + size_t(g.T[t * 3 + 1]) * 3;
            const float* c = P + size_t(g.T[t * 3 + 2]) * 3;
            double e1[3] = {double(b[0]) - a[0], double(b[1]) - a[1], double(b[2]) - a[2]};
            double e2[3] = {double(c[0]) - a[0], double(c[1]) - a[1], double(c[2]) - a[2]};
            n[0] = e1[1] * e2[2] - e1[2] * e2[1]; n[1] = e1[2] * e2[0] - e1[0] * e2[2]; n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        };
        auto uvAt = [&](uint32_t t, uint32_t vert) -> const float* {
            int k = g.T[t * 3] == vert ? 0 : g.T[t * 3 + 1] == vert ? 1 : 2;
            return &g.UV[size_t(t) * 6 + k * 2];
        };
        float charts[4][2];
        double normalSum[3] = {}, totalArea2 = 0;
        int creases = 0;
        int nCharts = 0;
        for (uint32_t i = start[v]; i < start[v + 1]; i++) {
            uint32_t t = list[i];
            double n[3];
            tnorm(t, n);
            double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (len > 0) {
                double nn[3] = {n[0] / len, n[1] / len, n[2] / len};
                q.addPlane0(nn[0], nn[1], nn[2], len * 0.5);
                if (features & 1) {
                    for (int k = 0; k < 3; k++) normalSum[k] += n[k];
                    totalArea2 += len;
                }
            }
            if (hasUV && nCharts < 4) {
                const float* cu = uvAt(t, uint32_t(v));
                bool found = false;
                for (int c = 0; c < nCharts; c++) if (uvSame(cu, charts[c])) { found = true; break; }
                if (!found) { charts[nCharts][0] = cu[0]; charts[nCharts][1] = cu[1]; nCharts++; }
            }
            for (int k = 0; k < 3; k++) if (g.T[t * 3 + k] != v) ep[ne++] = {g.T[t * 3 + k], t};
        }
        std::sort(ep, ep + ne, [](const E& x, const E& y) { return x.w < y.w; });
        auto dot = [](const double* a, const double* b) {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        };
        if ((features & 1) && totalArea2 > 0) {
            // 用面积加权的法线方差提高高曲率区域的平面权重（最多 4 倍），
            // 保留沿平面、柱面母线滑动的自由度。
            double var = 1.0 - dot(normalSum, normalSum) / (totalArea2 * totalArea2);
            double w = 1 + std::clamp(50.0 * var, 0.0, 3.0);
            q.xx *= w; q.xy *= w; q.xz *= w; q.yy *= w; q.yz *= w; q.zz *= w;
        }
        const float* pv = P + v * 3;
        auto edgePlane = [&](uint32_t w, uint32_t t, double weight) {
            const float* pw = P + size_t(w) * 3;
            double e[3] = {double(pw[0]) - pv[0], double(pw[1]) - pv[1], double(pw[2]) - pv[2]};
            double n[3];
            tnorm(t, n);
            double b[3] = {e[1] * n[2] - e[2] * n[1], e[2] * n[0] - e[0] * n[2], e[0] * n[1] - e[1] * n[0]};
            double bl = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
            if (bl == 0) return;
            for (auto& c : b) c /= bl;
            double L2 = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
            q.addPlane0(b[0], b[1], b[2], weight * L2);
        };
        uint8_t f = 0;
        if (hasUV) {
            if (nCharts == 2) f |= UVSEAM;
            else if (nCharts >= 3) f |= UVSEAM | UVPIN;
        }
        for (size_t i = 0; i < ne;) {
            size_t j = i;
            while (j < ne && ep[j].w == ep[i].w) j++;
            if (j - i == 1) { f |= BORDER; edgePlane(ep[i].w, ep[i].t, o.borderWeight); }
            else if (j - i > 2) f |= PERMLOCK;
            else {
                if (o.sides) {
                    uint8_t a = (*o.sides)[ep[i].t], b = (*o.sides)[ep[i+1].t];
                    if ((a & (b >> 3)) || (b & (a >> 3)) || ((a | (a >> 3)) & 7) != ((b | (b >> 3)) & 7))
                        f |= PERMLOCK;
                }
                if (features & 6) {
                    double a[3], b[3];
                    tnorm(ep[i].t, a);
                    tnorm(ep[i + 1].t, b);
                    double denom = std::sqrt(dot(a, a) * dot(b, b));
                    if (denom > 0) {
                        double cosine = dot(a, b) / denom;
                        if ((features & 2) && cosine <= 0.7071067811865476) {
                            creases++;
                            edgePlane(ep[i].w, ep[i].t, 30.0);
                            edgePlane(ep[i].w, ep[i + 1].t, 30.0);
                        }
                        // 薄片的急折返边（≥120°）；不把二面角解释成实际壁厚。
                        if ((features & 4) && cosine <= -0.5) f |= PERMLOCK;
                    }
                }
                if (groups && g.G[ep[i].t] != g.G[ep[i + 1].t]) {
                    edgePlane(ep[i].w, ep[i].t, o.groupWeight);
                    edgePlane(ep[i].w, ep[i + 1].t, o.groupWeight);
                }
                if (hasUV) {
                    uint32_t t0 = ep[i].t, t1 = ep[i + 1].t, w = ep[i].w;
                    if (!uvSame(uvAt(t0, uint32_t(v)), uvAt(t1, uint32_t(v))) || !uvSame(uvAt(t0, w), uvAt(t1, w))) {
                        f |= UVSEAM;
                        edgePlane(w, t0, o.uvWeight);
                        edgePlane(w, t1, o.uvWeight);
                    }
                }
            }
            if (colorEdge && memcmp(&g.Col[v * 4], &g.Col[size_t(ep[i].w) * 4], 8) != 0) {
                // 这条边跨颜色边界：加一个法向沿边（切平面内）的平面，点往边界方向挪就有代价
                uint32_t w = ep[i].w;
                double dc = 0;
                for (int c = 0; c < 3; c++) {
                    double d = (double(g.Col[v * 4 + c]) - double(g.Col[size_t(w) * 4 + c])) * (1.0 / 256.0);
                    dc += d * d;
                }
                if (dc > 32.0 * 32.0) {
                    const float* pw = P + size_t(w) * 3;
                    double e[3] = {double(pw[0]) - pv[0], double(pw[1]) - pv[1], double(pw[2]) - pv[2]};
                    double n[3];
                    tnorm(ep[i].t, n);
                    double nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    double en = nl > 0 ? (e[0] * n[0] + e[1] * n[1] + e[2] * n[2]) / (nl * nl) : 0;
                    double a[3] = {e[0] - en * n[0], e[1] - en * n[1], e[2] - en * n[2]};
                    double al = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
                    if (al > 0) {
                        for (auto& c : a) c /= al;
                        double L2 = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
                        q.addPlane0(a[0], a[1], a[2], o.colorEdge * L2 * dc / (255.0 * 255.0));
                    }
                }
            }
            i = j;
        }
        if ((f & BORDER) && (f & UVSEAM)) f |= UVPIN;
        if (((features & 4) || o.sides) && (f & BORDER)) f |= PERMLOCK;
        if (creases == 1 || creases >= 3) f |= PERMLOCK;
        if (o.protectedVertices && (*o.protectedVertices)[v]) f |= PERMLOCK;
        g.Q[v] = q.toFloat();
        g.fl[v] = f;
    });
    if (features & 8) lockSmallParts(g, start, list);
    return g;
}

// 选格子大小，使非空格子数接近 want（用三角形重心的抽样估计）
inline double pickCell(const Ctx& g, const float* lo, const float* hi, size_t want) {
    // 抽样数随块数走（每块约 40 个点就估得准），二分估算每轮都要去重，抽太多是小模型的主要固定开销
    size_t nt = g.nt(), step = std::max<size_t>(1, nt / std::clamp<size_t>(want * 40, 20000, 200000));
    std::vector<float> cs;
    cs.reserve(3 * ((nt + step - 1) / step));
    for (size_t t = 0; t < nt; t += step)
        for (int j = 0; j < 3; j++)
            cs.push_back((g.P[g.T[t * 3] * 3 + j] + g.P[g.T[t * 3 + 1] * 3 + j] + g.P[g.T[t * 3 + 2] * 3 + j]) / 3);
    double ext = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], 1e-20f});
    double a = ext / 2000, b = ext * 1.01;
    // 只需要判断去重后的格子数是否超过 want。小型开放寻址表，超过就提前结束。
    size_t slots = 8;
    while (slots < 2 * std::min(want + 1, cs.size() / 3)) slots <<= 1;
    std::vector<uint64_t> keys(slots);
    auto cellIdx = [](double v) -> uint64_t {
        if (!std::isfinite(v) || v <= 0.0) return 0;
        if (v >= 2097151.0) return 2097151u;
        return uint64_t(v);
    };
    for (int it = 0; it < 40; it++) {
        double c = std::sqrt(a * b);
        std::fill(keys.begin(), keys.end(), UINT64_MAX);
        size_t cnt = 0;
        for (size_t i = 0; i < cs.size(); i += 3) {
            uint64_t ix = cellIdx((cs[i] - lo[0]) / c), iy = cellIdx((cs[i + 1] - lo[1]) / c), iz = cellIdx((cs[i + 2] - lo[2]) / c);
            uint64_t key = ix << 42 | iy << 21 | iz;
            uint64_t hash = (key ^ (key >> 29)) * 0x9e3779b97f4a7c15ULL;
            size_t at = (hash ^ (hash >> 32)) & (slots - 1);
            while (keys[at] != UINT64_MAX && keys[at] != key) at = (at + 1) & (slots - 1);
            if (keys[at] == UINT64_MAX) {
                keys[at] = key;
                if (++cnt > want) break;
            }
        }
        if (cnt > want) a = c; else b = c;
        if (b / a < 1.02) break;
    }
    return std::sqrt(a * b);
}

// 仅细分远超预期的密集区域。采样只决定是否细分；格号仍逐面计算，之后统一重算接缝。
// 每个热点最多 4³ 个子格，位图去掉空格，避免对大片稀疏区域增加分块成本。
inline size_t refineHotCells(const Ctx& g, Buf<uint32_t>& ids, size_t& count, size_t want,
                             const float* lo, double off, double cell, int threads) {
    const size_t nt = g.nt();
    if (nt < 1000000 || want < 8 || count < 2) return 0;
    constexpr size_t stride = 41;
    std::vector<uint32_t> samples(count, 0);
    for (size_t t = 0; t < nt; t += stride) ++samples[ids[t]];
    size_t limit = std::max<size_t>(96000, 8 * (nt / want));
    size_t hot = 0;
    for (auto& s : samples) s = size_t(s) * stride > limit ? uint32_t(hot++) : UINT32_MAX;
    if (!hot) return 0;
    std::vector<uint64_t> used(hot, 0);
    parallelFor(nt, threads, 65536, [&](size_t t) {
        uint32_t h = samples[ids[t]];
        if (h == UINT32_MAX) return;
        uint32_t sub = 0;
        for (int j = 0; j < 3; ++j) {
            float ctr = (g.P[g.T[t*3]*3+j] + g.P[g.T[t*3+1]*3+j] + g.P[g.T[t*3+2]*3+j]) / 3;
            double q = std::isfinite(ctr) ? (double(ctr) - lo[j] + off) / cell : 0.;
            sub = (sub << 2) | std::min(3u, uint32_t((q - std::floor(q)) * 4));
        }
        ids[t] = uint32_t(count) + h * 64 + sub;
        std::atomic_ref<uint64_t> bits(used[h]);
        uint64_t bit = uint64_t(1) << sub;
        if (!(bits.load(std::memory_order_relaxed) & bit)) bits.fetch_or(bit, std::memory_order_relaxed);
    });
    std::vector<uint32_t> dense(count + hot * 64);
    size_t next = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t h = samples[i];
        if (h == UINT32_MAX) dense[i] = uint32_t(next++);
        else for (unsigned j = 0; j < 64; ++j)
            if ((used[h] >> j) & 1) dense[count + h * 64 + j] = uint32_t(next++);
    }
    parallelFor(nt, threads, 65536, [&](size_t t) { ids[t] = dense[ids[t]]; });
    count = next;
    return hot;
}

template <class MeshRef>
inline Mesh decimateImpl(MeshRef&& in, const DecimateOptions& o, DecimateStats& st) {
    int threads = o.threads > 0 ? o.threads : int(std::max(1u, std::thread::hardware_concurrency()));
    st.threads = threads;
    std::string gozHead = in.gozHead;
    auto t0 = Clock::now();
    Ctx g = makeCtxImpl(std::forward<MeshRef>(in), o, threads);
    st.setup = secs(t0);
    size_t target = std::max<size_t>(o.targetTris, 4);
    // 这些跨遍复用（块的数组按容量复用，但块数下降时释放多余块，避免峰值与残留内存过高）
    std::vector<Part> parts;
    Buf<uint32_t> chunkOf, owner, tids, seamId;
    Buf<uint8_t> seam;
    int noProg = 0;
    GpuGrid gpu;

    for (int pi = 0; g.nt() > target && pi < 64; pi++) {
        if (gCancel.load()) throw Cancelled();
        auto tp = Clock::now();
        size_t nv = g.nv(), nt = g.nt();
        bool single = threads == 1 || nt < 20000;
        size_t pre = size_t(target * (1 + o.slack));
        size_t goal = !single && nt > pre ? std::max(pre, size_t(nt * o.keep)) : target;
        // ---- 切块：块数从 threads×chunksPerThread 开始，接缝点太多就少切
        // 下面每一步都按三角形 / 顶点并行，结果和线程调度无关
        chunkOf.resize(nt);
        seam.resize(nv);
        size_t nparts = 1, nseam = 0, refined = 0, nb = size_t(threads) * 4;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        if (!single) {
            std::vector<float> bb(nb * 6);
            parallelBlocks(nv, threads, nb, [&](size_t b, size_t s, size_t e) {
                float l[3] = {1e30f, 1e30f, 1e30f}, h[3] = {-1e30f, -1e30f, -1e30f};
                for (size_t i = s; i < e; i++)
                    for (int j = 0; j < 3; j++) {
                        float x = g.P[i * 3 + j];
                        if (std::isfinite(x)) { l[j] = std::min(l[j], x); h[j] = std::max(h[j], x); }
                    }
                for (int j = 0; j < 3; j++) { bb[b * 6 + j] = l[j]; bb[b * 6 + 3 + j] = h[j]; }
            });
            for (size_t b = 0; b < nb; b++)
                for (int j = 0; j < 3; j++) { lo[j] = std::min(lo[j], bb[b * 6 + j]); hi[j] = std::max(hi[j], bb[b * 6 + 3 + j]); }
            if (!(lo[0] <= hi[0] && lo[1] <= hi[1] && lo[2] <= hi[2])) {
                single = true;
                goal = target;
            } else {
                owner.resize(nv);
            }
        }
        constexpr size_t DENSE_MAX = 4 * 1024 * 1024;  // 密网格最多占 16 MiB；再稀疏就切到稀疏键映射，防离群点/细长模型爆内存
        for (size_t want = std::max(size_t(threads) * o.chunksPerThread, nt / (o.partTris ? o.partTris : 30000)); !single;) {
            double cell = pickCell(g, lo, hi, want);
            double off = (pi & 1) * 0.5 * cell;
            double ddim[3];
            for (int j = 0; j < 3; j++) ddim[j] = std::floor((double(hi[j]) - lo[j] + off) / cell) + 1.0;
            bool useDense = ddim[0] >= 1 && ddim[1] >= 1 && ddim[2] >= 1 &&
                            ddim[0] <= double(DENSE_MAX) && ddim[1] <= double(DENSE_MAX) && ddim[2] <= double(DENSE_MAX) &&
                            ddim[0] * ddim[1] * ddim[2] <= double(DENSE_MAX);
            if (useDense) {
                int dim[3] = {int(ddim[0]), int(ddim[1]), int(ddim[2])};
                size_t ncell = size_t(dim[0]) * dim[1] * dim[2];
                // 三角形重心所在的格子；用到的格子按格子编号顺序编成块号
                std::vector<uint32_t> denseOf(ncell, UINT32_MAX);
                bool onGpu = false;
                if (o.gpu) {
                    auto startGpu = Clock::now();
                    onGpu = gpu.assign(g.P.data(), nv, g.T.data(), nt, lo, off, cell, dim, chunkOf.data(), denseOf.data());
                    st.gpuCalls += onGpu;
                    st.gpuTime += secs(startGpu);
                }
                if (!onGpu) parallelFor(nt, threads, 65536, [&](size_t t) {
                    int c[3];
                    for (int j = 0; j < 3; j++) {
                        float ctr = (g.P[g.T[t * 3] * 3 + j] + g.P[g.T[t * 3 + 1] * 3 + j] + g.P[g.T[t * 3 + 2] * 3 + j]) / 3;
                        double q = std::isfinite(ctr) ? (double(ctr) - lo[j] + off) / cell : 0.0;
                        c[j] = std::clamp(int(std::floor(q)), 0, dim[j] - 1);
                    }
                    uint32_t k = uint32_t((size_t(c[0]) * dim[1] + c[1]) * dim[2] + c[2]);
                    chunkOf[t] = k;
                    std::atomic_ref<uint32_t> occupied(denseOf[k]);
                    if (occupied.load(std::memory_order_relaxed) != 0)
                        occupied.store(0, std::memory_order_relaxed);
                });
                nparts = 0;
                for (auto& d : denseOf) if (d != UINT32_MAX) d = uint32_t(nparts++);
                parallelFor(nt, threads, 65536, [&](size_t t) { chunkOf[t] = denseOf[chunkOf[t]]; });
            } else {
                // 稀疏格子：把重心格子坐标打包成 64 位键（各 21 位），并行去重得到唯一非空格子列表
                Buf<uint64_t> triKey(nt);
                std::vector<std::vector<uint64_t>> blkKeys(nb);
                parallelBlocks(nt, threads, nb, [&](size_t b, size_t s, size_t e) {
                    auto& loc = blkKeys[b];
                    loc.reserve(std::min<size_t>(e - s, want * 2 + 64));
                    auto clamp21 = [](double q) -> uint64_t {
                        if (!std::isfinite(q) || q <= 0.0) return 0;
                        if (q >= 2097151.0) return 2097151u;
                        return uint64_t(q);
                    };
                    for (size_t t = s; t < e; t++) {
                        uint64_t c[3];
                        for (int j = 0; j < 3; j++) {
                            float ctr = (g.P[g.T[t * 3] * 3 + j] + g.P[g.T[t * 3 + 1] * 3 + j] + g.P[g.T[t * 3 + 2] * 3 + j]) / 3;
                            c[j] = clamp21((double(ctr) - lo[j] + off) / cell);
                        }
                        uint64_t key = c[0] << 42 | c[1] << 21 | c[2];
                        triKey[t] = key;
                        loc.push_back(key);
                        if (loc.size() >= 65536) {
                            std::sort(loc.begin(), loc.end());
                            loc.erase(std::unique(loc.begin(), loc.end()), loc.end());
                        }
                    }
                    std::sort(loc.begin(), loc.end());
                    loc.erase(std::unique(loc.begin(), loc.end()), loc.end());
                });
                std::vector<uint64_t> uniq;
                for (auto& loc : blkKeys) uniq.insert(uniq.end(), loc.begin(), loc.end());
                std::sort(uniq.begin(), uniq.end());
                uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
                nparts = uniq.size();
                parallelFor(nt, threads, 65536, [&](size_t t) {
                    chunkOf[t] = uint32_t(std::lower_bound(uniq.begin(), uniq.end(), triKey[t]) - uniq.begin());
                });
            }
            refined = refineHotCells(g, chunkOf, nparts, want, lo, off, cell, threads);
            // 接缝点：碰到两个以上块的顶点。owner 记第一个抢到的块，之后来的不是同一块就标接缝
            parallelFor(nv, threads, 65536, [&](size_t v) { owner[v] = UINT32_MAX; seam[v] = 0; });
            parallelFor(nt, threads, 65536, [&](size_t t) {
                uint32_t c = chunkOf[t];
                for (int k = 0; k < 3; k++) {
                    uint32_t v = g.T[t * 3 + k];
                    std::atomic_ref<uint32_t> ow(owner[v]);
                    uint32_t cur = ow.load(std::memory_order_relaxed);
                    if (cur == c) continue;
                    if (cur == UINT32_MAX && ow.compare_exchange_strong(cur, c, std::memory_order_relaxed)) continue;
                    if (cur != c) std::atomic_ref<uint8_t>(seam[v]).store(1, std::memory_order_relaxed);
                }
            });
            std::vector<size_t> cnt(nb, 0);
            parallelBlocks(nv, threads, nb, [&](size_t b, size_t s, size_t e) {
                size_t k = 0;
                for (size_t v = s; v < e; v++) k += seam[v];
                cnt[b] = k;
            });
            nseam = 0;
            for (size_t k : cnt) nseam += k;
            if (nseam <= o.seamShare * goal / 2) break;
            want = want * 6 / 10;
            if (want < 2) { single = true; goal = target; }
        }
        if (single) {
            nparts = 1;
            nseam = 0;
            goal = target;
            parallelFor(nt, threads, 65536, [&](size_t t) { chunkOf[t] = 0; });
            parallelFor(nv, threads, 65536, [&](size_t v) { seam[v] = 0; });
        }
        PassStat ps;
        ps.refined = single ? 0 : refined;
        ps.fromTris = nt; ps.goal = goal; ps.parts = nparts; ps.seamVerts = nseam;
        // 按块号做计数排序（分段计数再并行填），每块里的三角形仍按编号从小到大
        std::vector<uint32_t> pstart(nparts + 1, 0);
        tids.resize(nt);
        {
            std::vector<uint32_t> cnt(nb * nparts, 0);
            parallelBlocks(nt, threads, nb, [&](size_t b, size_t s, size_t e) {
                uint32_t* c = &cnt[b * nparts];
                for (size_t t = s; t < e; t++) c[chunkOf[t]]++;
            });
            uint32_t run = 0;
            for (size_t p = 0; p < nparts; p++) {
                pstart[p] = run;
                for (size_t b = 0; b < nb; b++) { uint32_t k = cnt[b * nparts + p]; cnt[b * nparts + p] = run; run += k; }
            }
            pstart[nparts] = run;
            parallelBlocks(nt, threads, nb, [&](size_t b, size_t s, size_t e) {
                uint32_t* c = &cnt[b * nparts];
                for (size_t t = s; t < e; t++) tids[c[chunkOf[t]]++] = uint32_t(t);
            });
        }
        // 大块先做：按块大小从大到小排进 parts[0..nparts)，这样下一遍的大块总是复用上一遍最大块的容量，零二次扩容
        std::vector<uint32_t> order(nparts);
        for (size_t i = 0; i < nparts; i++) order[i] = uint32_t(i);
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return pstart[a + 1] - pstart[a] > pstart[b + 1] - pstart[b]; });
        ps.maxPart = pstart[order[0] + 1] - pstart[order[0]];
        Buf<uint32_t>().swap(chunkOf);
        Buf<uint32_t>().swap(owner);
        ps.cut = secs(tp);
        auto tb = Clock::now();
        if (parts.size() < nparts) parts.resize(nparts);
        {
            std::atomic<size_t> nextPart{0};
            parallelFor(size_t(std::min<int>(threads, int(nparts))), threads, 1, [&](size_t) {
                std::vector<uint64_t> rk, rk2;
                for (size_t i; (i = nextPart.fetch_add(1, std::memory_order_relaxed)) < nparts;) {
                    uint32_t p = order[i];
                    parts[i].opt = &o;
                    parts[i].build(g, &tids[pstart[p]], pstart[p + 1] - pstart[p], seam, rk, rk2);
                }
            });
        }
        Buf<uint32_t>().swap(tids);
        // 建块完成后，后续折叠与合并只需要极少数的接缝顶点（通常 < 2%）和标志；
        // 把接缝点拷到紧凑小数组后立刻释放旧全局网格 g 和切块临时数组，避免它们和折叠期的堆/池扩张、合并期新网格 h 叠在一起拉高内存峰值。
        seamId.resize(nv);
        uint32_t ns = 0;
        for (size_t v = 0; v < nv; v++) if (seam[v]) seamId[v] = ns++;
        bool hasCol = !g.Col.empty(), hasMask = !g.M.empty(), hasUV = !g.UV.empty(), hasG = !g.G.empty();
        Buf<float> seamP(size_t(ns) * 3);
        Buf<uint16_t> seamCol(hasCol ? size_t(ns) * 4 : 0);
        Buf<uint16_t> seamM(hasMask ? size_t(ns) : 0);
        Buf<Quadric> seamQ(ns);
        Buf<double> seamTravel(o.maxError > 0 ? ns : 0);
        Buf<uint8_t> seamFl(ns);
        if (ns > 0) {
            parallelFor(nv, threads, 65536, [&](size_t v) {
                if (!seam[v]) return;
                uint32_t s = seamId[v];
                memcpy(&seamP[size_t(s) * 3], &g.P[v * 3], 12);
                if (hasCol) memcpy(&seamCol[size_t(s) * 4], &g.Col[v * 4], 8);
                if (hasMask) seamM[s] = g.M[v];
                seamQ[s] = g.Q[v];
                if (!seamTravel.empty()) seamTravel[s] = g.travel[v];
                seamFl[s] = g.fl[v];
            });
        }
        g = Ctx{};
        if (gCancel.load()) throw Cancelled();
        parallelFor(nparts, threads, 1, [&](size_t p) { parts[p].buildEdges(); });
        ps.build = secs(tb);

        // ---- 一轮一轮抬阈值
        size_t cur = nt;
        double tau = 0;
        int stuck = 0;
        std::atomic<int64_t> budget{0};
        for (int round = 0; round < 200 && cur > goal; round++) {
            if (single) tau = INFINITY;
            else {
                std::vector<float> smp;
                smp.reserve(std::max<size_t>(65536, nparts * 16));
                size_t per = std::max<size_t>(16, 65536 / nparts);
                for (size_t pi2 = 0; pi2 < nparts; pi2++) {
                    const Part& p = parts[pi2];
                    size_t nh = p.heap.size(), n = nh + p.over.size(), step = std::max<size_t>(1, n / per);
                    for (size_t i = 0; i < n; i += step) smp.push_back(i < nh ? p.heap[i].cost : p.over[i - nh].cost);
                }
                if (smp.empty()) break;
                double q = std::clamp(0.6 * double(cur - goal) / 2 / (1.5 * cur), 1e-4, 0.95);
                size_t k = std::min(smp.size() - 1, size_t(q * smp.size()));
                std::nth_element(smp.begin(), smp.begin() + k, smp.end());
                tau = std::max({double(smp[k]), tau * 1.25, 1e-30});
            }
            budget.store(int64_t(cur - goal));
            int batch = goal == target ? 0 : int(std::clamp<int64_t>(int64_t(cur - goal) / (int64_t(threads) * 64), 1, 256));
            // 即使预减面只比最终目标多几面，也不能让一个线程批次提前跨过最终目标。
            if (goal - target <= size_t(threads) * (batch + 1)) batch = 0;
            std::atomic<size_t> removed{0};
            parallelFor(nparts, threads, 1, [&](size_t i) { removed += parts[i].run(tau, budget, batch); });
            if (gCancel.load()) throw Cancelled();
            cur -= removed;
            ps.rounds++;
            if (removed == 0) { tau *= 8; if (++stuck > 8) break; }
            else stuck = 0;
            if (single) break;
        }
        ps.time = secs(tp);
        // ---- 合并成新的全局网格
        auto tm = Clock::now();
        std::vector<size_t> vOff(nparts + 1, ns), tOff(nparts + 1, 0);
        parallelFor(nparts, threads, 1, [&](size_t p) {
            size_t a = 0;
            for (const PartVert& pv : parts[p].V) a += !(pv.fl & DEAD) && !seam[pv.gid];
            vOff[p + 1] = a;
        });
        for (size_t p = 0; p < nparts; p++) {
            vOff[p + 1] += vOff[p];
            tOff[p + 1] = tOff[p] + parts[p].alive;
        }
        Ctx h;
        size_t NV = vOff[nparts], NT = tOff[nparts];
        h.P.resize(NV * 3); h.Q.resize(NV); h.fl.resize(NV); h.T.resize(NT * 3);
        if (o.maxError > 0) h.travel.resize(NV);
        if (hasCol) h.Col.resize(NV * 4);
        if (hasMask) h.M.resize(NV);
        if (hasUV) h.UV.resize(NT * 6);
        if (hasG) h.G.resize(NT);
        if (ns > 0) {
            parallelFor(ns, threads, 65536, [&](size_t s) {
                memcpy(&h.P[s * 3], &seamP[s * 3], 12);
                if (hasCol) memcpy(&h.Col[s * 4], &seamCol[s * 4], 8);
                if (hasMask) h.M[s] = seamM[s];
                h.Q[s] = seamQ[s];
                if (!seamTravel.empty()) h.travel[s] = seamTravel[s];
                h.fl[s] = seamFl[s];
            });
        }
        // 本遍分块接缝不参与折叠，位置、属性和误差矩阵均沿用原值。
        parallelFor(nparts, threads, 1, [&](size_t p) {
            Part& P = parts[p];
            std::vector<uint32_t> nid(P.V.size(), UINT32_MAX);
            size_t k = vOff[p];
            for (size_t i = 0; i < P.V.size(); i++) {
                const PartVert& pv = P.V[i];
                if (pv.fl & DEAD) continue;
                if (seam[pv.gid]) { nid[i] = seamId[pv.gid]; continue; }
                nid[i] = uint32_t(k);
                memcpy(&h.P[k * 3], pv.p, 12);
                if (P.hasCol) memcpy(&h.Col[k * 4], &P.col[i * 4], 8);
                if (P.hasMask) h.M[k] = pv.mask;
                h.Q[k] = pv.q;
                if (!P.travel.empty()) h.travel[k] = P.travel[i];
                h.fl[k] = pv.fl & (BORDER | PERMLOCK | UVSEAM | UVPIN);
                k++;
            }
            size_t w = tOff[p];
            for (size_t t = 0; t < P.tdead.size(); t++) {
                if (P.tdead[t]) continue;
                for (int j = 0; j < 3; j++) h.T[w * 3 + j] = nid[P.tri[t * 3 + j]];
                if (P.hasUV) memcpy(&h.UV[w * 6], &P.uv[t * 6], 24);
                if (!h.G.empty()) h.G[w] = P.grp[t];
                w++;
            }
        });
        g = std::move(h);
        ps.merge = secs(tm);
        st.passes.push_back(ps);
        if (cur >= nt) {
            // 这一遍一条边都折不动：单块模式立刻停，分块模式最多再试一遍错开网格，防止空转 64 遍
            if (single || ++noProg >= 2) break;
        } else {
            noProg = 0;
        }
    }

    // 连续大数组立即归还；parts 含上万个小 vector，fastExit 时交由进程退出由内核一次性回收（~20ms，在 ZBrush 100ms 轮询唤醒前已退完），比用户态逐块 free 快 0.6s
    {
        if (o.fastExit) keepUntilExit(std::move(parts));
        else std::vector<Part>().swap(parts);
        Buf<uint32_t>().swap(chunkOf); Buf<uint32_t>().swap(owner); Buf<uint32_t>().swap(tids); Buf<uint32_t>().swap(seamId);
        Buf<uint8_t>().swap(seam);
        Buf<Quadric>().swap(g.Q);
        st.maxTravel = g.travel.empty() ? 0.0 : *std::max_element(g.travel.begin(), g.travel.end());
        Buf<double>().swap(g.travel);
        Buf<uint8_t>().swap(g.fl);
    }

    // 输出：去掉没被用到的顶点（并行：标出用到的点，按原来的编号顺序编新号）
    Mesh out;
    size_t gnv = g.nv(), nb = size_t(threads) * 4;
    Buf<uint32_t> remap(gnv);
    parallelFor(gnv, threads, 65536, [&](size_t v) { remap[v] = 0; });
    parallelFor(g.T.size(), threads, 65536, [&](size_t i) { std::atomic_ref<uint32_t>(remap[g.T[i]]).store(1, std::memory_order_relaxed); });
    std::vector<size_t> used(nb + 1, 0);
    parallelBlocks(gnv, threads, nb, [&](size_t b, size_t s, size_t e) {
        size_t k = 0;
        for (size_t v = s; v < e; v++) k += remap[v];
        used[b + 1] = k;
    });
    for (size_t b = 0; b < nb; b++) used[b + 1] += used[b];
    out.P.resize(used[nb] * 3);
    if (!g.Col.empty()) out.C.resize(used[nb]);
    if (!g.M.empty()) out.M.resize(used[nb]);
    parallelBlocks(gnv, threads, nb, [&](size_t b, size_t s, size_t e) {
        uint32_t k = uint32_t(used[b]);
        for (size_t v = s; v < e; v++) {
            if (!remap[v]) { remap[v] = UINT32_MAX; continue; }
            remap[v] = k;
            memcpy(&out.P[size_t(k) * 3], &g.P[v * 3], 12);
            if (!g.Col.empty()) {
                auto c8 = [&](int j) { return uint32_t(std::clamp((int(g.Col[v * 4 + j]) + 128) >> 8, 0, 255)); };
                out.C[k] = c8(3) << 24 | c8(0) << 16 | c8(1) << 8 | c8(2);
            }
            if (!g.M.empty()) out.M[k] = g.M[v];
            k++;
        }
    });
    out.T.resize(g.T.size());
    parallelFor(g.T.size(), threads, 65536, [&](size_t i) { out.T[i] = remap[g.T[i]]; });
    if (!g.UV.empty()) {
        out.UV.resize(g.UV.size());
        parallelBlocks(g.UV.size(), threads, nb, [&](size_t, size_t s, size_t e) {
            std::copy(g.UV.begin() + s, g.UV.begin() + e, out.UV.begin() + s);
        });
    }
    out.G.assign(g.G.begin(), g.G.end());
    out.gozHead = std::move(gozHead);
    if (o.gpu) st.gpuStatus = gpu.status();
    return out;
}

}  // namespace kmd

inline Mesh decimate(const Mesh& in, const DecimateOptions& o, DecimateStats& st) {
    return kmd::decimateImpl(in, o, st);
}

inline Mesh decimate(Mesh&& in, const DecimateOptions& o, DecimateStats& st) {
    return kmd::decimateImpl(std::move(in), o, st);
}
