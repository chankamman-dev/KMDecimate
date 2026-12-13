#pragma once
// 0.8 实验选项：仅将稠密分块的重心与格号交给 OpenCL。拓扑、接缝与折叠均留在 CPU。
// 只在首次请求时加载系统 OpenCL 1.2，无 SDK 或额外链接依赖。失败由调用方重算所有格号。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace kmd {
class GpuGrid {
    // Windows x64 OpenCL ABI。只取必要的核心入口，使用旧版队列接口以支持 1.2。
    using Handle = void*;
    using U = uint32_t;
    using Bits = uint64_t;
    using ContextNotify = void (WINAPI *)(const char*, const void*, size_t, void*);
    using BuildNotify = void (WINAPI *)(Handle, void*);
    int (WINAPI *clGetPlatformIDs)(U, Handle*, U*){};
    int (WINAPI *clGetDeviceIDs)(Handle, Bits, U, Handle*, U*){};
    int (WINAPI *clGetDeviceInfo)(Handle, U, size_t, void*, size_t*){};
    Handle (WINAPI *clCreateContext)(const intptr_t*, U, const Handle*, ContextNotify, void*, int*){};
    Handle (WINAPI *clCreateCommandQueue)(Handle, Handle, Bits, int*){};
    Handle (WINAPI *clCreateProgramWithSource)(Handle, U, const char**, const size_t*, int*){};
    int (WINAPI *clBuildProgram)(Handle, U, const Handle*, const char*, BuildNotify, void*){};
    Handle (WINAPI *clCreateKernel)(Handle, const char*, int*){};
    Handle (WINAPI *clCreateBuffer)(Handle, Bits, size_t, void*, int*){};
    int (WINAPI *clSetKernelArg)(Handle, U, size_t, const void*){};
    int (WINAPI *clEnqueueNDRangeKernel)(Handle, Handle, U, const size_t*, const size_t*, const size_t*, U, const Handle*, Handle*){};
    int (WINAPI *clEnqueueReadBuffer)(Handle, Handle, U, size_t, size_t, void*, U, const Handle*, Handle*){};
    int (WINAPI *clReleaseMemObject)(Handle){};
    int (WINAPI *clReleaseKernel)(Handle){};
    int (WINAPI *clReleaseProgram)(Handle){};
    int (WINAPI *clReleaseCommandQueue)(Handle){};
    int (WINAPI *clReleaseContext)(Handle){};

    HMODULE lib = nullptr;
    Handle ctx{}, queue{}, program{}, kernel{}, sides{};
    char message[256] = "not attempted";
    Bits deviceBytes = 0, allocationLimit = 0;
    bool failed = false;

    bool fail(const char* what, int code = 0) {
        failed = true;  // 本任务后续遍不再尝试
        std::snprintf(message, sizeof message, "%s (%d)", what, code);
        return false;
    }
    template<class F> bool load(F& f, const char* name) {
        FARPROC p = GetProcAddress(lib, name);
        if (!p) return fail(name);
        static_assert(sizeof f == sizeof p);
        std::memcpy(&f, &p, sizeof p);
        return true;
    }

    bool init() {
        if (GetEnvironmentVariableW(L"KMDEC_TEST_NO_GPU", nullptr, 0)) return fail("GPU test disabled");
        lib = LoadLibraryExW(L"OpenCL.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) return fail("OpenCL unavailable", int(GetLastError()));
#define KMDEC_CL(name) if (!load(name, #name)) return false
        KMDEC_CL(clGetPlatformIDs);
        KMDEC_CL(clGetDeviceIDs);
        KMDEC_CL(clGetDeviceInfo);
        KMDEC_CL(clCreateContext);
        KMDEC_CL(clCreateCommandQueue);
        KMDEC_CL(clCreateProgramWithSource);
        KMDEC_CL(clBuildProgram);
        KMDEC_CL(clCreateKernel);
        KMDEC_CL(clCreateBuffer);
        KMDEC_CL(clSetKernelArg);
        KMDEC_CL(clEnqueueNDRangeKernel);
        KMDEC_CL(clEnqueueReadBuffer);
        KMDEC_CL(clReleaseMemObject);
        KMDEC_CL(clReleaseKernel);
        KMDEC_CL(clReleaseProgram);
        KMDEC_CL(clReleaseCommandQueue);
        KMDEC_CL(clReleaseContext);
#undef KMDEC_CL
        constexpr Bits GPU = 1u << 2;
        constexpr U MAX_ALLOC = 0x1010, GLOBAL_MEM = 0x101f, DEVICE_NAME = 0x102b, DOUBLE_FP = 0x1032;
        Handle platforms[16], device = nullptr;
        U np = 0;
        int rc = clGetPlatformIDs(16, platforms, &np);
        if (rc != 0) return fail("OpenCL platforms", rc);
        for (U i = 0; i < std::min(np, 16u); ++i) {
            Handle devices[16];
            U nd = 0;
            if (clGetDeviceIDs(platforms[i], GPU, 16, devices, &nd)) continue;
            for (U j = 0; j < std::min(nd, 16u); ++j) {
                Bits fp = 0, bytes = 0, cap = 0;
                Handle d = devices[j];
                if (clGetDeviceInfo(d, DOUBLE_FP, sizeof fp, &fp, nullptr) || !fp ||
                    clGetDeviceInfo(d, GLOBAL_MEM, sizeof bytes, &bytes, nullptr) ||
                    clGetDeviceInfo(d, MAX_ALLOC, sizeof cap, &cap, nullptr) || bytes <= deviceBytes) continue;
                device = d;
                deviceBytes = bytes;
                allocationLimit = cap;
            }
        }
        if (!device) return fail("OpenCL FP64 GPU unavailable");
        ctx = clCreateContext(nullptr, 1, &device, nullptr, nullptr, &rc);
        if (!ctx) return fail("OpenCL context", rc);
        queue = clCreateCommandQueue(ctx, device, 0, &rc);
        if (!queue) return fail("OpenCL queue", rc);
        // 与 CPU 路径保持同一加法顺序。先以双精度除 3 再舍入到 float，避免 GPU 快速倒数近似。
        const char* source = R"CLC(
#pragma OPENCL EXTENSION cl_khr_fp64 : enable
#pragma OPENCL FP_CONTRACT OFF
inline uint axis(__global const float* p, uint3 v, float lo, double off, double cell, int dim) {
    float sum = (p[3 * v.x] + p[3 * v.y]) + p[3 * v.z];
    float ctr = convert_float_rte((double)sum / 3.0);
    double q = isfinite(ctr) ? ((double)ctr - lo + off) / cell : 0.0;
    return convert_uint_rtz(clamp(q, 0.0, (double)(dim - 1)));
}
__kernel void grid(__global const float* p, __global const uint* t, __global uint* out,
                   float x, float y, float z, double off, double cell, int nx, int ny, int nz) {
    size_t i = get_global_id(0);
    uint3 v = vload3(i, t);
    uint a = axis(p,     v, x, off, cell, nx);
    uint b = axis(p + 1, v, y, off, cell, ny);
    uint c = axis(p + 2, v, z, off, cell, nz);
    out[i] = (a * ny + b) * nz + c;
}
// 按三个正交视向计算三角形朝向，零分量单独处理，避免整块平面被锁住。
__kernel void facing(__global const float* p, __global const uint* t, __global uchar* result) {
    size_t i = get_global_id(0);
    uint3 v = vload3(i, t);
    double3 a = convert_double3(vload3(v.x,p));
    double3 b = convert_double3(vload3(v.y,p)) - a;
    double3 c = convert_double3(vload3(v.z,p)) - a;
    double3 n = b.yzx*c.zxy - b.zxy*c.yzx;
    result[i] = (n.x>0) | ((n.y>0)<<1) | ((n.z>0)<<2) |
                ((n.x<0)<<3) | ((n.y<0)<<4) | ((n.z<0)<<5);
}
)CLC";
        program = clCreateProgramWithSource(ctx, 1, &source, nullptr, &rc);
        if (!program) return fail("OpenCL program", rc);
        rc = clBuildProgram(program, 1, &device, "-cl-std=CL1.2", nullptr, nullptr);
        if (rc) return fail("OpenCL build", rc);
        kernel = clCreateKernel(program, "grid", &rc);
        if (!kernel) return fail("OpenCL grid", rc);
        if (clGetDeviceInfo(device, DEVICE_NAME, sizeof message, message, nullptr))
            std::snprintf(message, sizeof message, "OpenCL GPU");
        else message[sizeof message - 1] = 0;
        return true;
    }

public:
    GpuGrid() = default;
    GpuGrid(const GpuGrid&) = delete;
    GpuGrid& operator=(const GpuGrid&) = delete;
    ~GpuGrid() {
        if (sides) clReleaseKernel(sides);
        if (kernel) clReleaseKernel(kernel);
        if (program) clReleaseProgram(program);
        if (queue) clReleaseCommandQueue(queue);
        if (ctx) clReleaseContext(ctx);
        if (lib) FreeLibrary(lib);
    }
    const char* status() const { return message; }

    bool facing(const float* p, size_t nv, const U* t, size_t nt, uint8_t* out) {
        if (failed || !nv || !nt || nv > UINT32_MAX/3 || nt > UINT32_MAX/3) return false;
        if (!kernel && !init()) return false;
        int rc = 0;
        if (!sides) sides = clCreateKernel(program, "facing", &rc);
        if (!sides) return fail("OpenCL normal signs", rc);
        size_t sizes[3] = {nv * 12, nt * 12, nt};
        if (sizes[0] + sizes[1] + nt > std::min<Bits>(deviceBytes/4, 3ull<<30) ||
            std::max(sizes[0],sizes[1]) > allocationLimit) return fail("GPU memory budget");
        struct Buffers {
            GpuGrid& owner;
            Handle mem[3]{};
            ~Buffers() { for (Handle h : mem) if (h) owner.clReleaseMemObject(h); }
        } b{*this};
        void* host[] = {const_cast<float*>(p), const_cast<U*>(t), nullptr};
        for (U i=0;i<3;i++) {
            b.mem[i] = clCreateBuffer(ctx,i==2 ? 2 : 36,sizes[i],host[i],&rc);
            if (!b.mem[i]) return fail("OpenCL contour buffer", rc);
            rc = clSetKernelArg(sides,i,sizeof(Handle),&b.mem[i]);
            if (rc) return fail("OpenCL contour args", rc);
        }
        rc = clEnqueueNDRangeKernel(queue,sides,1,nullptr,&nt,nullptr,0,nullptr,nullptr);
        if (rc) return fail("OpenCL contour", rc);
        rc = clEnqueueReadBuffer(queue,b.mem[2],1,0,nt,out,0,nullptr,nullptr);
        return !rc || fail("OpenCL contour read",rc);
    }

    // 输入为已验证的 Mesh。denseOf 初始全 UINT32_MAX，失败时保持不变，chunkOf 可由 CPU 覆盖。
    bool assign(const float* p, size_t nv, const U* t, size_t nt, const float* lo, double off,
                double cell, const int* dim, U* chunkOf, U* denseOf) {
        if (failed) return false;
        if (!nv || !nt || nv > UINT32_MAX / 3 || nt > UINT32_MAX / 3 ||
            !std::isfinite(off) || !(cell > 0) || !std::isfinite(cell)) return fail("grid bounds");
        size_t cells = 1;
        for (int j = 0; j < 3; j++) {
            if (dim[j] <= 0 || !std::isfinite(lo[j]) || cells * dim[j] > 4194304u) return fail("grid dimensions");
            cells *= dim[j];
        }
        if (!kernel && !init()) return false;
        size_t xyz = nv * 12, tri = nt * 12, ids = nt * 4;
        // 限制显存占用；设备报告的总量并不等于当前空闲量，若实际分配失败仍回退。
        if (xyz + tri + ids > std::min<Bits>(deviceBytes / 4, 3ull << 30) ||
            std::max(xyz, tri) > allocationLimit) return fail("GPU memory budget");
        struct Buffers {
            GpuGrid& owner;
            Handle mem[3]{};
            ~Buffers() { for (Handle h : mem) if (h) owner.clReleaseMemObject(h); }
        } b{*this};
        constexpr Bits INPUT_COPY = (1u << 2) | (1u << 5), OUTPUT = 1u << 1;
        int rc = 0;
        b.mem[0] = clCreateBuffer(ctx, INPUT_COPY, xyz, const_cast<float*>(p), &rc);
        if (!b.mem[0]) return fail("OpenCL points", rc);
        b.mem[1] = clCreateBuffer(ctx, INPUT_COPY, tri, const_cast<U*>(t), &rc);
        if (!b.mem[1]) return fail("OpenCL triangles", rc);
        b.mem[2] = clCreateBuffer(ctx, OUTPUT, ids, nullptr, &rc);
        if (!b.mem[2]) return fail("OpenCL output", rc);
        U idx = 0;
        auto arg = [&](auto value) { return (rc = clSetKernelArg(kernel, idx++, sizeof value, &value)) == 0; };
        if (!arg(b.mem[0]) || !arg(b.mem[1]) || !arg(b.mem[2]) ||
            !arg(lo[0]) || !arg(lo[1]) || !arg(lo[2]) || !arg(off) || !arg(cell) ||
            !arg(dim[0]) || !arg(dim[1]) || !arg(dim[2])) return fail("OpenCL arguments", rc);
        rc = clEnqueueNDRangeKernel(queue, kernel, 1, nullptr, &nt, nullptr, 0, nullptr, nullptr);
        if (rc) return fail("OpenCL dispatch", rc);
        rc = clEnqueueReadBuffer(queue, b.mem[2], 1, 0, ids, chunkOf, 0, nullptr, nullptr);
        if (rc) return fail("OpenCL readback", rc);
        for (size_t i = 0; i < nt; ++i) {
            if (chunkOf[i] >= cells) {
                std::fill_n(denseOf, cells, UINT32_MAX);
                return fail("invalid GPU cell");
            }
            denseOf[chunkOf[i]] = 0;
        }
        return true;
    }
};
} // namespace kmd
