#pragma once
#include "decimate.h"
#include <immintrin.h>

namespace contour {
// 正负两组标记。采用 double 差积，和 CPU 求正交投影的有向面积符号一致。
inline uint8_t scalar(const Mesh& m, size_t t) {
    const float* a = m.P.data() + m.T[3*t]*3;
    const float* b = m.P.data() + m.T[3*t+1]*3;
    const float* c = m.P.data() + m.T[3*t+2]*3;
    uint8_t flags = 0;
    for (int i=0;i<3;++i) {
        int j=(i+1)%3,k=(i+2)%3;
        double n = (double(b[j])-a[j])*(double(c[k])-a[k]) - (double(b[k])-a[k])*(double(c[j])-a[j]);
        flags |= uint8_t(((n>0) | ((n<0)<<3))<<i);
    }
    return flags;
}

// 同时计算 4 面，单独的指令集目标让无 AVX2 的机器继续使用通用构建。
__attribute__((target("avx2"))) inline void avx(const Mesh& m, size_t t, size_t end, uint8_t* out) {
    const float* p = m.P.data();
    for (;t+4<=end;t+=4) {
        const uint32_t* v = &m.T[3*t];
        __m256d points[3][3];
        for (int i=0;i<3;i++) {
            auto idx = _mm_setr_epi32(3*v[i],3*v[i+3],3*v[i+6],3*v[i+9]);
            for (int j=0;j<3;j++) {
                auto q = _mm256_cvtps_pd(_mm_i32gather_ps(p+j,idx,4));
                points[i][j] = i ? _mm256_sub_pd(q,points[0][j]) : q;
            }
        }
        unsigned signs[4]{};
        for (int i=0;i<3;++i) {
            int j=(i+1)%3,k=(i+2)%3;
            auto n = _mm256_sub_pd(_mm256_mul_pd(points[1][j],points[2][k]),
                                   _mm256_mul_pd(points[1][k],points[2][j]));
            auto zero = _mm256_setzero_pd();
            unsigned pos = _mm256_movemask_pd(_mm256_cmp_pd(n,zero,_CMP_GT_OQ));
            unsigned neg = _mm256_movemask_pd(_mm256_cmp_pd(n,zero,_CMP_LT_OQ));
            for (int h=0;h<4;h++) signs[h] |= (((pos>>h)&1) | (((neg>>h)&1)<<3)) << i;
        }
        for(int h=0;h<4;h++) out[t+h] = uint8_t(signs[h]);
    }
    for (;t<end;t++) out[t] = scalar(m,t);
}
inline std::vector<uint8_t> facing(const Mesh& m, int threads, bool useGpu, bool simd, std::string& backend) {
    std::vector<uint8_t> out(m.nt());
    if (useGpu) {
        kmd::GpuGrid gpu;
        if (gpu.facing(m.P.data(), m.nv(), m.T.data(), m.nt(), out.data())) {
            backend = "OpenCL";
            return out;
        }
    }
    bool vectorize = simd && m.nv() <= INT32_MAX/3 && __builtin_cpu_supports("avx2");
    backend = vectorize ? "AVX2" : "scalar";
    kmd::parallelBlocks(m.nt(), threads, size_t(threads)*4, [&](size_t, size_t b, size_t e) {
        if (vectorize) avx(m,b,e,out.data());
        else for (;b<e;b++) out[b]=scalar(m,b);
    });
    return out;
}
}  // namespace contour
