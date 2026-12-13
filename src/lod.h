#pragma once
// 渐进模式使用一条全局有序的 QEM 折叠链，所有层级共用原始顶点和面编号。
// 缓存仅记录成功折叠的边。命中时仍由 plan/collapse 校验拓扑并插值颜色、遮罩和每角 UV。
#include "decimate.h"
#include <array>
#include <functional>
#include <memory>
#include <numeric>
#include <share.h>
#include <wincrypt.h>

namespace kmd::lod {

using Digest = std::array<BYTE, 32>;

class Sha256 {
    HCRYPTPROV provider = 0;
    HCRYPTHASH state = 0;
public:
    Sha256() {
        if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
            throw std::runtime_error("无法初始化 LOD 缓存校验");
        if (!CryptCreateHash(provider, CALG_SHA_256, 0, 0, &state)) {
            CryptReleaseContext(provider, 0);
            throw std::runtime_error("无法创建 LOD 缓存校验");
        }
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    ~Sha256() {
        CryptDestroyHash(state);
        CryptReleaseContext(provider, 0);
    }
    void bytes(const void* data, size_t n) {
        auto p = static_cast<const BYTE*>(data);
        while (n) {
            if (gCancel.load()) throw Cancelled();
            DWORD chunk = DWORD(std::min<size_t>(n, 1u << 22));
            if (!CryptHashData(state, p, chunk, 0)) throw std::runtime_error("LOD 缓存校验失败");
            p += chunk;
            n -= chunk;
        }
    }
    template<class T> void array(const std::vector<T>& v) {
        uint64_t n = v.size();
        bytes(&n, sizeof n);
        bytes(v.data(), v.size() * sizeof(T));
    }
    Digest finish() {
        Digest digest{};
        DWORD n = DWORD(digest.size());
        if (!CryptGetHashParam(state, HP_HASHVAL, digest.data(), &n, 0) || n != digest.size())
            throw std::runtime_error("无法读取 LOD 缓存校验结果");
        return digest;
    }
};

// 不含目标面数，缓存中的任意前缀可直接生成新的层级。文件名和 GoZ 名字不影响几何。
inline Digest inputKey(const Mesh& in, const DecimateOptions& o) {
    Sha256 hash;
    hash.array(in.P); hash.array(in.T); hash.array(in.C);
    hash.array(in.M); hash.array(in.G); hash.array(in.UV);
    double knobs[] = {double(o.preset), double(o.protect), o.maxError, o.borderWeight, o.groupWeight,
                      o.colorWeight, o.colorEdge, o.maskWeight, o.uvWeight, o.flipCos};
    hash.bytes(knobs, sizeof knobs);
    const std::vector<uint8_t> empty;
    hash.array(o.protectedVertices ? *o.protectedVertices : empty);
    hash.array(o.sides ? *o.sides : empty);
    return hash.finish();
}

struct Step { uint32_t a, b; };
struct Header {
    std::array<char, 8> magic = {'K','M','D','L','O','D','1','\0'};
    Digest key{};
    uint64_t count = 0, remaining = 0, exhausted = 0;
    Digest checksum{};
};
static_assert(sizeof(Header) == 96 && sizeof(Step) == 8);

inline Digest checksum(const Header& h, const std::vector<Step>& steps) {
    Sha256 hash;
    hash.bytes(&h, offsetof(Header, checksum));
    hash.array(steps);
    return hash.finish();
}

// 长度与输入上限都通过后再分配内存。内容变动、校验失败、缓存深度不足时重新求解。
inline bool load(const std::wstring& path, const Mesh& in, size_t target, const Digest& key,
                 Header& h, std::vector<Step>& steps, bool& replace) {
    using File = std::unique_ptr<FILE, decltype(&fclose)>;
    File fp(_wfsopen(path.c_str(), L"rb", _SH_DENYWR), fclose);
    if (!fp) {
        if (errno == ENOENT) return false;
        throw std::runtime_error("无法打开 LOD 缓存文件");
    }
    const auto expected = h.magic;
    size_t n = fread(&h, 1, sizeof h, fp.get());
    if (n < expected.size() || h.magic != expected)
        throw std::runtime_error("指定的缓存路径已有其他文件，请更换路径");
    replace = true;
    if (n != sizeof h || h.key != key || h.exhausted > 1 || h.count > in.nv() ||
        h.remaining > in.nt() || (!h.exhausted && h.remaining > target) ||
        h.remaining + h.count > in.nt() || h.remaining + 2 * h.count < in.nt()) return false;
    if (_fseeki64(fp.get(), 0, SEEK_END) ||
        _ftelli64(fp.get()) != int64_t(sizeof h + h.count * sizeof(Step)) ||
        _fseeki64(fp.get(), sizeof h, SEEK_SET)) return false;
    steps.resize(size_t(h.count));
    if (h.count && fread(steps.data(), sizeof(Step), steps.size(), fp.get()) != steps.size()) return false;
    return h.checksum == checksum(h, steps);
}

inline void storeCache(const std::wstring& path, const Digest& key, const std::vector<Step>& steps,
                       size_t remaining, bool exhausted, bool replace) {
    Header h;
    h.key = key; h.count = steps.size(); h.remaining = remaining; h.exhausted = exhausted;
    h.checksum = checksum(h, steps);
    std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                       std::to_wstring(GetCurrentThreadId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("无法创建临时 LOD 缓存文件");
    try {
        auto write = [&](const void* buf, size_t n) {
            auto p = static_cast<const BYTE*>(buf);
            while (n) {
                if (gCancel.load()) throw Cancelled();
                DWORD size = DWORD(std::min<size_t>(n, 1u << 22)), done = 0;
                if (!WriteFile(file, p, size, &done, nullptr) || done != size)
                    throw std::runtime_error("写入 LOD 缓存失败，请检查磁盘空间");
                p += size; n -= size;
            }
        };
        write(&h, sizeof h);
        write(steps.data(), steps.size() * sizeof(Step));
        BOOL ok = FlushFileBuffers(file);
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
        // 只有本次读取时已存在且格式匹配的文件才允许被替换。防止与层级输出同名。
        if (replace) {
            std::unique_ptr<FILE, decltype(&fclose)> old(_wfsopen(path.c_str(), L"rb", _SH_DENYWR), fclose);
            std::array<char, 8> magic{};
            if (!old || fread(magic.data(), 1, magic.size(), old.get()) != magic.size() || magic != h.magic)
                throw std::runtime_error("LOD 缓存文件已被修改，取消替换");
        }
        DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), flags))
            throw std::runtime_error("无法替换 LOD 缓存文件");
    } catch (...) {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        DeleteFileW(tmp.c_str());
        throw;
    }
}

inline Mesh snapshot(const Part& part, const std::string& name, double& maxTravel) {
    Mesh out;
    out.gozHead = name;
    std::vector<uint32_t> ids(part.V.size());
    for (size_t t = 0; t < part.tdead.size(); ++t)
        if (!part.tdead[t]) for (int k = 0; k < 3; ++k) ids[part.tri[t*3+k]] = 1;
    size_t nv = std::accumulate(ids.begin(), ids.end(), size_t(0));
    out.P.reserve(nv * 3);
    if (part.hasCol) out.C.reserve(nv);
    if (part.hasMask) out.M.reserve(nv);
    maxTravel = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (!ids[i]) continue;
        const PartVert& pv = part.V[i];
        ids[i] = uint32_t(out.nv());
        out.P.insert(out.P.end(), pv.p, pv.p + 3);
        if (!part.travel.empty()) maxTravel = std::max(maxTravel, part.travel[i]);
        if (part.hasCol) {
            auto ch = [&](int k) { return std::min(255u, (part.col[4*i+k] + 128u) >> 8); };
            out.C.push_back((ch(3) << 24) | (ch(0) << 16) | (ch(1) << 8) | ch(2));
        }
        if (part.hasMask) out.M.push_back(pv.mask);
    }
    out.T.reserve(part.alive * 3);
    if (part.hasUV) out.UV.reserve(part.alive * 6);
    if (!part.grp.empty()) out.G.reserve(part.alive);
    for (size_t t = 0; t < part.tdead.size(); ++t) {
        if ((t & 65535) == 0 && gCancel.load()) throw Cancelled();
        if (part.tdead[t]) continue;
        for (int k = 0; k < 3; ++k) out.T.push_back(ids[part.tri[t*3+k]]);
        if (part.hasUV) out.UV.insert(out.UV.end(), &part.uv[t*6], &part.uv[t*6] + 6);
        if (!part.grp.empty()) out.G.push_back(part.grp[t]);
    }
    return out;
}

using OnLevel = std::function<void(size_t, const Mesh&)>;

// onLevel(目标三角面数, 快照) 由细到粗调用。最粗一级由返回值交给常规保存和回导流程。
inline Mesh solve(const Mesh& input, DecimateOptions opt, DecimateStats& st, std::vector<size_t> targets,
                  const std::wstring& cacheFile, const OnLevel& onLevel, bool& cacheHit) {
    if (targets.empty() || input.nt() == 0 || input.nt() > UINT32_MAX / 3 || input.nv() > UINT32_MAX / 3)
        throw std::runtime_error("LOD 需要有效网格和至少一个目标面数");
    for (auto& n : targets) n = std::min(input.nt(), std::max<size_t>(4, n));
    std::sort(targets.begin(), targets.end(), std::greater<size_t>());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    if (targets.size() > 1 && !onLevel) throw std::runtime_error("没有指定 LOD 层级输出");
    auto start = Clock::now();
    st = {};
    st.threads = 1;
    if (opt.gpu) st.gpuStatus = "LOD global CPU queue";
    cacheHit = false;
    Digest key{};
    Header header;
    std::vector<Step> steps;
    bool replace = false;
    if (!cacheFile.empty()) {
        key = inputKey(input, opt);
        cacheHit = load(cacheFile, input, targets.back(), key, header, steps, replace);
        if (!cacheHit) steps.clear();
    }
    Part part;
    part.opt = &opt;
    part.replaying = cacheHit;
    {
        // 初始矩阵和邻接可并行构建，折叠和回放保持单一顺序。
        int prepareThreads = opt.threads > 0 ? opt.threads : int(std::max(1u, std::thread::hardware_concurrency()));
        auto g = makeCtxImpl(input, opt, prepareThreads);
        if (gCancel.load()) throw Cancelled();
        Buf<uint8_t> seams(input.nv(), 0);
        Buf<uint32_t> tids(input.nt());
        std::iota(tids.begin(), tids.end(), 0u);
        std::vector<uint64_t> rk, rk2;
        part.build(g, tids.data(), input.nt(), seams, rk, rk2);
    }
    st.setup = secs(start);
    auto t0 = Clock::now();
    PassStat pass;
    pass.fromTris = pass.maxPart = input.nt();
    pass.goal = targets.back();
    pass.parts = 1;
    pass.rounds = 1;
    if (!cacheHit && targets.back() < part.alive) {
        part.buildEdges();
        part.heap.swap(part.over);
        part.tauCur = INFINITY;
        heapMake(part.heap);
    }
    pass.build = secs(t0);
    size_t cursor = 0, iterations = 0;
    Mesh out;
    for (size_t target : targets) {
        while (part.alive > target) {
            if ((iterations++ & 4095) == 0 && gCancel.load()) throw Cancelled();
            Step edge;
            if (cacheHit) {
                if (cursor == steps.size()) {
                    if (!header.exhausted || header.remaining != part.alive)
                        throw std::runtime_error("LOD 缓存面数不匹配");
                    break;
                }
                edge = steps[cursor++];
                if (edge.a >= part.V.size() || edge.b >= part.V.size() || edge.a == edge.b ||
                    ((part.V[edge.a].fl | part.V[edge.b].fl) & DEAD))
                    throw std::runtime_error("LOD 缓存包含无效顶点");
            } else {
                if (part.heap.empty()) break;
                HeapE h = part.heap.front();
                heapPop(part.heap);
                if (!part.valid(h)) continue;
                edge = {h.a, h.b};
            }
            double x[3], cost;
            uint32_t u, v;
            if (!part.plan(edge.a, edge.b, u, v, x, cost) || !part.collapse(u, v, x, nullptr)) {
                if (cacheHit) throw std::runtime_error("LOD 缓存折叠不满足几何约束");
                continue;
            }
            if (!cacheHit) {
                if (!cacheFile.empty()) steps.push_back(edge);
                if (part.heap.size() > 6 * part.alive + 1024) {
                    std::erase_if(part.heap, [&](const HeapE& h){ return !part.valid(h); });
                    heapMake(part.heap);
                }
            }
            gRemoved.store(input.nt() - part.alive, std::memory_order_relaxed);
        }
        if (gCancel.load()) throw Cancelled();
        auto snap = Clock::now();
        Mesh level = snapshot(part, input.gozHead, st.maxTravel);
        pass.merge += secs(snap);
        if (target == targets.back()) out = std::move(level);
        else onLevel(target, level);
    }
    if (!cacheFile.empty() && !cacheHit)
        storeCache(cacheFile, key, steps, part.alive, part.heap.empty() && part.alive > targets.back(), replace);
    pass.time = secs(t0) - pass.merge;
    st.passes.push_back(pass);
    return out;
}

} // namespace kmd::lod
