#pragma once
#include "decimate.h"
#include <sstream>
#include <iomanip>
#include <numeric>

namespace batch {
struct Plan {
    int stage=0, ordinal=0, total=0;
    size_t budget=0;
    uint64_t id=0;
    double weight=1;
};
struct Item {
    size_t triangles=0;
    double score=0;
    uint64_t fingerprint=0;
    size_t target=0;
};

// 用相邻三角面法线分散度和顶点色反差判定细节。面积归一项防止极细小附件耗尽总预算。
inline Item describe(const Mesh& m, double weight) {
    struct Sum { float x=0,y=0,z=0,n=0; };
    std::vector<Sum> sums(m.nv());
    double contrast=0, area=0;
    uint64_t hash=14695981039346656037ull;
    for (size_t i=0;i<m.nt();++i) {
        if ((i & 65535)==0 && kmd::gCancel.load()) throw kmd::Cancelled();
        const uint32_t* v=m.T.data()+3*i;
        auto p=&m.P[3*v[0]], q=&m.P[3*v[1]], r=&m.P[3*v[2]];
        double a=double(q[0])-p[0], b=double(q[1])-p[1], c=double(q[2])-p[2];
        double d=double(r[0])-p[0], e=double(r[1])-p[1], f=double(r[2])-p[2];
        double x=b*f-c*e, y=c*d-a*f, z=a*e-b*d, len=std::sqrt(x*x+y*y+z*z);
        area += len;
        for(int j=0;j<3;++j) {
            auto& s=sums[v[j]];
            hash=(hash ^ v[j])*1099511628211ull;
            if(len>0){s.x+=float(x/len);s.y+=float(y/len);s.z+=float(z/len);s.n++;}
            if(!m.C.empty()){
                auto u=m.C[v[j]], w=m.C[v[(j+1)%3]];
                for(int k=0;k<24;k+=8) contrast+=std::abs(int((u>>k)&255)-int((w>>k)&255));
            }
        }
    }
    for (float v : m.P) {
        uint32_t bits;
        std::memcpy(&bits,&v,sizeof bits);
        hash=(hash ^ bits)*1099511628211ull;
    }
    double variance=0;
    for(auto s:sums) if (s.n) variance+=std::max(0.,1.-(s.x*s.x+s.y*s.y+s.z*s.z)/double(s.n*s.n));
    double bend=std::sqrt(variance/std::max<size_t>(1,m.nv()));
    double detail=1+std::min(6.,bend*15)+std::min(2.,contrast/(m.nt()*9.*40.));
    double score=weight * detail * std::pow(std::max(area,1e-20),0.25)*std::pow(double(m.nt()),0.75);
    if (!(score>0) || !std::isfinite(score)) throw std::runtime_error("无效的子工具权重或几何");
    return {m.nt(),score,hash,0};
}

// 饱和项先分走各自上限，剩余按最大余数法分配，配额总和精确守恒。
inline void allocate(std::vector<Item>& rows, size_t budget) {
    size_t minimum=0, capacity=0;
    for(auto& r:rows){r.target=std::min<size_t>(4,r.triangles); minimum+=r.target; capacity+=r.triangles;}
    if (budget<minimum) throw std::runtime_error("总面数太小，无法为每件分配基础面数");
    size_t left=std::min(budget,capacity)-minimum;
    while(left) {
        double sum=0;
        for(auto& r:rows) if(r.target<r.triangles) sum+=r.score;
        if (!(sum>0) || !std::isfinite(sum)) throw std::runtime_error("分配权重异常");
        size_t initial=left;
        bool capped=false;
        std::vector<std::pair<double,size_t>> fractions;
        for (size_t i=0;i<rows.size();i++){
            Item& r=rows[i];
            if (r.target==r.triangles) continue;
            double share=initial*(r.score/sum);
            size_t n=std::min({left,r.triangles-r.target,size_t(share)});
            r.target+=n; left-=n;
            if(r.target==r.triangles) capped=true;
            else fractions.emplace_back(-double(share-n),i);
        }
        if(capped) continue;
        std::sort(fractions.begin(),fractions.end());
        for(auto [rest,i]:fractions) if(left){rows[i].target++;left--;}
        if(left==initial) throw std::runtime_error("无法分配总面数");
    }
}

// 分析阶段按顺序积累。启用应用阶段前检查批次、顺序、几何指纹，防止套用上一次的计划。
inline size_t step(const std::wstring& dir, const Plan& p, const Mesh& mesh) {
    if (!p.stage || p.ordinal<0 || p.ordinal>=p.total || !p.budget) throw std::runtime_error("批量参数无效");
    const auto file=dir+L"smart.plan";
    std::vector<Item> rows;
    int applied=0;
    if (p.stage==2 || p.ordinal) {
        auto bytes=readAll(file);
        std::istringstream in(std::string(bytes.begin(),bytes.end()));
        uint64_t id; size_t budget; int total,count;
        if (!(in>>id>>budget>>total>>count>>applied) || id!=p.id || budget!=p.budget || total!=p.total ||
            count!=(p.stage==1?p.ordinal:p.total) || applied!=(p.stage==1?0:p.ordinal))
            throw std::runtime_error("批量计划不匹配，请重新分析");
        rows.resize(count);
        for(auto& row:rows)
            if (!(in>>row.triangles>>row.score>>row.fingerprint>>row.target) || !(row.score>0) ||
                !std::isfinite(row.score) || row.triangles>UINT32_MAX || row.target>row.triangles)
                throw std::runtime_error("批量计划损坏");
    }
    Item item=describe(mesh,p.weight);
    if (p.stage==1) {
        rows.push_back(item);
        if (int(rows.size())==p.total) allocate(rows,p.budget);
    } else {
        auto& saved=rows[p.ordinal];
        if (saved.fingerprint!=item.fingerprint || saved.triangles!=item.triangles || !saved.target)
            throw std::runtime_error("子工具几何或顺序已变化，请重新分析");
        applied++;
    }
    std::ostringstream out;
    out<<p.id<<' '<<p.budget<<' '<<p.total<<' '<<rows.size()<<' '<<applied<<'\n'<<std::setprecision(17);
    for(auto r:rows) out<<r.triangles<<' '<<r.score<<' '<<r.fingerprint<<' '<<r.target<<'\n';
    writeAll(file+L".tmp",out.str());
    if (!MoveFileExW((file+L".tmp").c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING))
        throw std::runtime_error("批量计划写入失败");
    return rows[p.ordinal].target;
}
}  // namespace batch
