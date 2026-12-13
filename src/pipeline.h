#pragma once
#include "contour.h"
#include "batch.h"
#include "spatial.h"
#include "lod.h"
#include <filesystem>

namespace pipeline {
namespace fs = std::filesystem;
struct Settings {
    double scale=1, wall=0, surface=0;
    bool contour=false, audit=false, repair=false, simd=true;
    int levels=0;
    std::vector<double> percentages;
    std::wstring cache;
    batch::Plan batch;
    bool lod() const { return levels || !percentages.empty() || !cache.empty(); }
    void validate() const {
        if (!(scale>=0.001 && scale<=10000) || !(wall>=0 && wall<=100) || !(surface>=0 && surface<=100))
            throw std::runtime_error("毫米比例或容差越界");
        if (surface && lod()) throw std::runtime_error("表面误差复核与 LOD 缓存不能同时开启");
        if (levels==1 || levels>5 || percentages.size()>16) throw std::runtime_error("LOD 级数无效");
        if (!(batch.weight>=0.099999 && batch.weight<=10)) throw std::runtime_error("权重越界");
        if (batch.stage && (!batch.total || !batch.budget || batch.ordinal>=batch.total))
            throw std::runtime_error("批量计划缺少参数");
    }
};

struct Results {
    size_t locked=0, cleaned=0, levels=0;
    double measured=-1;
    int attempts=0;
    bool hit=false;
    std::string backend="off";
    std::string audit;
    std::wstring folder;
    std::string fields() const {
        std::ostringstream s;
        s<<std::setprecision(9)<<" thin_vertices="<<locked<<" contour="<<backend<<" removed_bad="<<cleaned
         <<" surface_mm="<<measured<<" attempts="<<attempts<<" lod_levels="<<levels<<" cache_hit="<<hit<<audit;
        if(!folder.empty()) s<<" lod_dir="<<toUtf8(folder);
        return s.str();
    }
};
inline std::string counts(const spatial::Report& r, std::string prefix) {
    std::ostringstream s;
    s<<" "<<prefix<<"degenerate="<<r.degenerate<<" "<<prefix<<"duplicate="<<r.duplicate
     <<" "<<prefix<<"boundary="<<r.boundary<<" "<<prefix<<"nonmanifold="<<r.nonmanifold
     <<" "<<prefix<<"winding="<<r.winding<<" "<<prefix<<"intersections="<<r.intersections;
    return s.str();
}

inline Mesh run(Mesh&& m, DecimateOptions o, DecimateStats& st, const Settings& s, Results& result,
                const std::wstring& output, bool plugin) {
    int threads=o.threads>0?o.threads:int(std::max(1u,std::thread::hardware_concurrency()));
    auto cancelled=[](){if(kmd::gCancel.load()) throw kmd::Cancelled();};
    cancelled();
    if (s.audit || s.repair) o.fastExit=false;
    if (s.audit || s.repair) result.audit = counts(spatial::inspect(m,threads),"in_");
    if (s.repair) {
        result.cleaned=spatial::repair(m);
        if(!m.nt()) throw std::runtime_error("清理后无有效三角面，已停止");
    }
    std::vector<uint8_t> walls, signs;
    if (s.wall>0) {
        walls=spatial::thinWalls(m,s.wall/s.scale,threads);
        result.locked=std::count(walls.begin(),walls.end(),uint8_t(1));
        o.protectedVertices=&walls;
    }
    if (s.contour) {
        signs=contour::facing(m,threads,o.gpu,s.simd,result.backend);
        o.sides=&signs;
    }
    cancelled();
    Mesh out;
    if (s.lod()) {
        std::vector<size_t> goals;
        auto clamp=[&](size_t n){return std::min(m.nt(),std::max<size_t>(4,n));};
        if (s.percentages.empty()) {
            size_t end=clamp(o.targetTris);
            goals.push_back(end);
            // 面数按等比递减，最后一级采用用户指定的面数。
            for(int i=1;i<s.levels;i++)
                goals.push_back(clamp(size_t(std::round(m.nt()*std::pow(double(end)/m.nt(),double(i)/s.levels)))));
        } else for(double p:s.percentages) goals.push_back(clamp(size_t(m.nt()*p/100)));
        std::sort(goals.begin(),goals.end(),std::greater<size_t>());
        goals.erase(std::unique(goals.begin(),goals.end()),goals.end());
        const fs::path main(output);
        std::wstring cache=s.cache;
        fs::path root=main.parent_path()/L"LOD";
        if (plugin) {
            fs::create_directories(root);
            auto name=s.batch.total?L"batch-"+std::to_wstring(s.batch.ordinal):L"last";
            cache=(root/(name+L".kmc")).wstring();
        }
        size_t level=0;
        auto save=[&](size_t target,const Mesh& levelMesh) {
            cancelled();
            if (!plugin) {
                auto f=main.parent_path()/(main.stem().wstring()+L"_lod"+std::to_wstring(++level)+main.extension().wstring());
                saveMesh(f.wstring(),levelMesh);
            } else {
                if(result.folder.empty()) {
                    auto folder=root/(std::to_wstring(std::chrono::system_clock::now().time_since_epoch().count())+
                                     L"-"+std::to_wstring(GetCurrentProcessId()));
                    if(!fs::create_directory(folder)) throw std::runtime_error("不能创建 LOD 文件夹");
                    result.folder=folder.wstring();
                }
                auto file=fs::path(result.folder)/(L"LOD"+std::to_wstring(++level)+L"_"+std::to_wstring(target)+L".GoZ");
                saveMesh(file.wstring(),levelMesh);
            }
        };
        out=kmd::lod::solve(m,o,st,goals,cache,save,result.hit);
        if (plugin) save(goals.back(),out);
        result.levels=goals.size();
    } else if (s.surface>0) {
        // 独立于累计位移的经验阈值。仅接受实际双向复核通过的候选，原网格是保底解。
        o.fastExit=false;
        size_t lo=std::min(m.nt(),std::max<size_t>(4,o.targetTris)), hi=m.nt(), goal=lo;
        bool accepted=false;
        for(int i=0;i<6 && goal<m.nt();++i) {
            cancelled();
            o.targetTris=goal;
            kmd::gRemoved=0;
            DecimateStats trial;
            Mesh candidate=decimate(static_cast<const Mesh&>(m),o,trial);
            ++result.attempts;
            double error=spatial::surfaceError(m,candidate,threads)*s.scale;
            if(!std::isfinite(error) || error<0) throw std::runtime_error("表面误差复核失败");
            if(error<=s.surface) {
                if(!accepted || candidate.nt()<out.nt()) {
                    out=std::move(candidate); st=std::move(trial); result.measured=error; accepted=true;
                }
                hi=goal;
                if(i==0) break;
            } else lo=goal;
            if(hi<=lo+1) break;
            goal=lo+(hi-lo)/2;
        }
        if (plugin && accepted && out.nt()>=m.nt() && !result.cleaned)
            throw std::runtime_error("当前表面容差或保护设置下无法减少面数，原模型未回导");
        if (plugin && !accepted && !result.cleaned)
            throw std::runtime_error("表面误差复核未找到合适的减面结果，原模型未回导");
        if (!accepted) {out=std::move(m); result.measured=0; st.threads=threads;}
    } else out=decimate(std::move(m),o,st);
    if (!out.nt()) throw std::runtime_error("减面结果没有有效三角形");
    cancelled();
    if (s.audit || s.repair) result.audit+=counts(spatial::inspect(out,threads),"out_");
    cancelled();
    return out;
}
} // namespace pipeline
