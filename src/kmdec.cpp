// KMDecimate 命令行原型：读模型 → 减面 → 写模型，并打印各阶段耗时。
// 用法：kmdec 输入.obj|.GoZ|.stl 输出.obj|.GoZ [--percent 10 | --tris N | --verts N]
//        [--threads N] [--chunks K] [--part T] [--slack S] [--border W] [--groups W] [--color W] [--coloredge W]
#include "decimate.h"
#include "pipeline.h"
#include "update.h"
#include <windows.h>
#include <psapi.h>
#include <condition_variable>

static constexpr char version[] = "1.1.0";

// 记录各遍的主要阶段（秒）。切块和建堆已经包含在 time 内，合并单独计时。
static std::string passLog(const DecimateStats& st) {
    std::ostringstream out;
    out << " version=" << version << std::fixed << std::setprecision(4) << " setup_s=" << st.setup;
    for (size_t i = 0; i < st.passes.size(); ++i) {
        auto& p = st.passes[i];
        out << " pass" << (i+1) << "=" << p.fromTris << ',' << p.goal << ','
            << p.parts << ',' << p.maxPart << ',' << p.seamVerts << ',' << p.rounds << ','
            << p.cut << ',' << p.build << ',' << std::max(0.0, p.time - p.cut - p.build) << ',' << p.merge;
    }
    return out.str();
}

static double peakCommitMiB() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof pmc))
        return double(pmc.PeakPagefileUsage) / (1024.0 * 1024.0);
    return -1.0;
}

static void systemAvailMiB(double& phys, double& page) {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) {
        phys = double(ms.ullAvailPhys) / (1024.0 * 1024.0);
        page = double(ms.ullAvailPageFile) / (1024.0 * 1024.0);
    } else {
        phys = page = -1.0;
    }
}

static void usage() {
    printf("用法：kmdec 输入 输出 [--percent P | --tris N | --verts N] [--threads N] [--chunks K] [--part T] [--slack S] [--border W] [--groups W] [--color W] [--coloredge W] [--mask W] [--uv W]\n"
           "  [--preset 0|1|2] [--protect 0..15] [--max-error 位移上限] [--gpu 0|1] [--memory-mib MiB]\n"
           "  [--mm-per-unit 1] [--wall-mm 0] [--surface-mm 0] [--contour 0|1] [--simd 0|1]\n"
           "  [--audit 0|1] [--repair 0|1] [--lod 50,25,10] [--cache file.kmc]\n"
           "  --threads 1 = 经典单线程 QEM（对照组）；默认用全部逻辑核\n");
}

// 前台窗口属于 ZBrush（或者是 ZBrush“没有响应”时 Windows 换上的 Ghost 窗口）：这时按的 Esc 才算取消
static bool zbrushInFront() {
    HWND h = GetForegroundWindow();
    if (!h) return false;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (wcscmp(cls, L"Ghost") == 0) {
        wchar_t title[256] = {};
        if (GetWindowTextW(h, title, 256) > 0) {
            for (wchar_t* p = title; *p; p++) *p = towlower(*p);
            if (wcsstr(title, L"zbrush") != nullptr) return true;
        }
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId()) return true;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    bool zb = QueryFullProcessImageNameW(p, 0, path, &n) && n >= 10 && _wcsicmp(path + n - 10, L"zbrush.exe") == 0;
    CloseHandle(p);
    return zb;
}

// 监视线程：每 0.1 秒写一次 progress.bin（3 个 float：阶段 0 读 / 1 减面 / 2 写，完成比例 0–1，心跳计数），
// ZBrush 的 ZScript 读它显示进度条，心跳不动了就知道 exe 出事了。ZBrush 在前台时按 Esc → kmd::gCancel
struct Monitor {
    std::wstring dir;
    std::atomic<int> stage{0};
    std::atomic<size_t> toRemove{1};
    std::atomic<bool> done{false};
    std::mutex sleepMutex;
    std::condition_variable wake;
    std::thread th;
    explicit Monitor(const std::wstring& d) : dir(d) {
        GetAsyncKeyState(VK_ESCAPE);  // 忘掉点按钮之前按过的 Esc
        // 测试用：环境变量 KMDEC_TEST_CANCEL=秒数，到时间就当作按了 Esc
        const wchar_t* tc = _wgetenv(L"KMDEC_TEST_CANCEL");
        double cancelAt = tc ? _wtof(tc) : -1;
        th = std::thread([this, cancelAt] {
            float tick = 0;
            auto t0 = kmd::Clock::now();
            while (!done.load()) {
                if ((GetAsyncKeyState(VK_ESCAPE) & 0x8001) && zbrushInFront()) kmd::gCancel = true;
                if (cancelAt >= 0 && kmd::secs(t0) >= cancelAt) kmd::gCancel = true;
                int s = stage.load();
                double frac = s == 0 ? 0 : s == 2 ? 1 : std::min(1.0, double(kmd::gRemoved.load()) / double(std::max<size_t>(1, toRemove.load())));
                float rec[3] = {float(s), float(frac), tick += 1};
                std::wstring tmp = dir + L"progress.tmp", dst = dir + L"progress.bin";
                if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
                    fwrite(rec, sizeof rec, 1, f);
                    fclose(f);
                    MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);  // 整个换掉，ZBrush 读不到写了一半的文件
                }
                std::unique_lock<std::mutex> lock(sleepMutex);
                wake.wait_for(lock, std::chrono::milliseconds(100), [&]{ return done.load(); });
            }
        });
    }
    void stop() {
        if (!th.joinable()) return;
        { std::lock_guard<std::mutex> lock(sleepMutex); done = true; }
        wake.notify_one();
        th.join();
    }
    ~Monitor() { stop(); }
};

// ZScript 的 VarSave 存下的数字数组：e9 03 00 00、元素个数（u32），每个元素是类型字节 'F' 加一个 float32
static std::vector<float> readZvr(const std::wstring& path) {
    auto b = readAll(path);
    auto u32 = [&](size_t o) { uint32_t v; memcpy(&v, b.data() + o, 4); return v; };
    if (b.size() < 8 || u32(0) != 1001) throw std::runtime_error("不是 ZScript 存的 zvr 文件");
    uint32_t n = u32(4);
    std::vector<float> v;
    for (size_t i = 0, p = 8; i < n; i++, p += 5) {
        if (p + 5 > b.size() || b[p] != 'F') throw std::runtime_error("zvr 里有不认识的元素");
        float f;
        memcpy(&f, b.data() + p + 1, 4);
        v.push_back(f);
    }
    return v;
}

// 一次减面的参数，来自 job.zvr（0.3.1 起）或 job.txt
struct Job {
    std::wstring in, out;
    double percent = 10, detail = 1;  // detail：0 = 不保留顶点色，1–10 = 颜色细节
    double target = 0;                // 目标三角形数：大于 0 时按它减，不看百分比（重拓扑前的预减面用）
    double runId = -1;                // ZBrush 侧本次运行的编号（kdT0），用于精确关联 log.txt 与 zb_times.txt
    int groups = 0, threads = 0;
    int keepMask = 0, keepUV = 0;     // job.zvr 第 8/9 项（旧版 8 项任务默认为 0）
    DecimateOptions options;
    pipeline::Settings settings;
    std::string src;                  // 从哪读的，写进 log
};

// 二进制任务、文本后备和 CLI 共用参数验证，错误输入不允许悄悄变成“关闭保护”。
static int discrete(double v, int limit) {
    if (!std::isfinite(v) || v < 0 || v > limit || v != std::floor(v))
        throw std::runtime_error("开关或整数参数越界");
    return int(v);
}
static double amount(double v) {
    if (!std::isfinite(v) || v < 0 || v > 1e12) throw std::runtime_error("数值参数越界");
    return v;
}
static void advanced(DecimateOptions& o, double preset, double flags, double travel, double gpu, double memory) {
    o.preset = discrete(preset, 2);
    o.protect = discrete(flags, 15);
    o.maxError = amount(travel);
    o.gpu = discrete(gpu, 1) != 0;
    o.memoryMiB = amount(memory);
}

// 加载后按实际顶点、面、属性计算预检预算。估计含输入，不是分配器硬上限。
template<class Read>
static void production(pipeline::Settings& s, Read number) {
    s.scale=number(0);
    s.wall=number(1);
    s.surface=number(2);
    s.contour=discrete(number(3),1)!=0;
    s.audit=discrete(number(4),1)!=0;
    s.repair=discrete(number(5),1)!=0;
    s.levels=discrete(number(6),5);
    auto& b=s.batch;
    b.stage=discrete(number(7),2);
    b.ordinal=discrete(number(8),100000);
    b.total=discrete(number(9),100000);
    b.budget=discrete(number(10),100000000);
    b.id=uint64_t(amount(number(11)));
    b.weight=number(12);
    s.validate();
}

static double preflight(const Mesh& m, DecimateOptions& o, const pipeline::Settings& s) {
    s.validate();
    if (m.nt() > UINT32_MAX / 3 || m.nv() > UINT32_MAX / 3) throw std::runtime_error("网格超出 32 位索引范围");
    if (m.nt() == 0) throw std::runtime_error("模型没有可用三角形");
    // 随核数和模型大小选择块大小。用户传入 --part 时始终保留原值。
    if (!o.partTris) {
        int threads = o.threads > 0 ? o.threads : int(std::thread::hardware_concurrency());
        o.partTris = m.nt() >= 4000000 && threads >= 8 ? 12000 : 30000;
    }
    double estimate = 32 + (m.nv() * (204.0 + (!m.C.empty() ? 16 : 0) + (!m.M.empty() ? 4 : 0) +
                                   (o.maxError > 0 ? 16 : 0)) +
                          m.nt() * (75.0 + (!m.G.empty() ? 4 : 0) + (!m.UV.empty() ? 48 : 0))) / 1048576.0;
    if (s.lod()) estimate += (m.nt()*178.0 + m.nv()*40.0)/1048576.0;
    if (s.surface>0) estimate += (m.nt()*90.0 + m.nv()*24.0)/1048576.0;
    if (s.wall>0 || s.audit || s.repair || s.contour) estimate += (m.nt()*18.0 + m.nv())/1048576.0;
    double phys, page;
    systemAvailMiB(phys, page);
    double budget = o.memoryMiB;
    if (page >= 0) {
        PROCESS_MEMORY_COUNTERS pmc{};
        GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
        double current = pmc.PagefileUsage / 1048576.0;
        double safe = current + page * 0.90;
        budget = budget > 0 ? std::min(budget, safe) : safe;
    }
    if (budget > 0 && estimate > budget) {
        char msg[256];
        snprintf(msg, sizeof msg, "预计需 %.0f MiB，超过预检预算 %.0f MiB。请分开处理子工具或检查内存预算。", estimate, budget);
        throw std::runtime_error(msg);
    }
    return estimate;
}

// job.txt（ASCII 行）：KMDEC1 / 输入 / 输出 / 百分比 / 保留组 / 线程数 / 顶点色 / END。
// 顶点色：0 = 不保留；1–10 = 保留，数字是“颜色细节”。0.2 的 job 没有这一行，按 1 处理。
static Job readJobTxt(const std::wstring& path) {
    auto buf = readAll(path);
    std::vector<std::string> L;
    std::string cur;
    for (char c : buf) {
        if (c == '\n') { L.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    if (!cur.empty()) L.push_back(cur);
    if (L.size() < 6 || L[0] != "KMDEC1") throw std::runtime_error("job.txt 格式不对");
    auto wide = [](const std::string& s) { return std::wstring(s.begin(), s.end()); };  // 交换目录是纯 ASCII
    Job j;
    j.in = wide(L[1]);
    j.out = wide(L[2]);
    j.percent = atof(L[3].c_str());
    j.groups = atoi(L[4].c_str());
    j.threads = atoi(L[5].c_str());
    j.detail = L.size() < 7 || L[6] == "END" ? 1 : atof(L[6].c_str());
    if (L.size() > 8) {
        if (L[7] != "END" || L.size() < 16) throw std::runtime_error("job.txt 高级选项不完整");
        auto number = [&](size_t k) {
            const char* a = L[k].c_str();
            char* end;
            double v = strtod(a, &end);
            if (end == a || *end) throw std::runtime_error("job.txt 高级选项格式错误");
            return v;
        };
        advanced(j.options, number(8), number(9), number(10), number(11), number(12));
        j.keepMask = discrete(number(13), 1);
        j.keepUV = discrete(number(14), 1);
        j.target = amount(number(15));
        if (L.size()>16) {
            if (L.size()<29) throw std::runtime_error("job.txt 1.0 参数不完整");
            production(j.settings,[&](size_t i){return number(16+i);});
        }
    }
    j.src = "txt";
    return j;
}

// job.zvr（插件用 VarSave 存）：0 格式号 2 / 1 百分比 / 2 保留组 / 3 线程数 / 4 顶点色（0 = 不保留，1–10 = 颜色细节）/
// 5 插件同时写 job.txt 时 MemSaveToFile 的返回值（排查用）/ 6 这次减面的编号 / 7 目标三角形数（0 = 按百分比）。
// 输入输出固定是同目录的 in.GoZ、out.GoZ。
// ZBrush 2026 出现过 MemSaveToFile 写不进去、VarSave 正常的情况，所以插件改用 VarSave 交任务；zvr 读不了时退回同目录的 job.txt
// （插件每次开始都会删掉旧的 job.txt 和 job.zvr，所以不会读到上一次的任务）。
static Job readJob(const std::wstring& path, const std::wstring& dir) {
    if (lowerExt(path) != L".zvr") return readJobTxt(path);
    std::string why;
    try {
        auto v = readZvr(path);
        if (v.size() >= 5 && v[0] == 2) {
            Job j;
            j.in = dir + L"in.GoZ";
            j.out = dir + L"out.GoZ";
            j.percent = v[1];
            j.groups = discrete(v[2], 1);
            j.threads = discrete(v[3], 1024);
            j.detail = v[4];
            j.runId = v.size() > 6 ? double(v[6]) : -1.0;
            j.target = v.size() > 7 ? v[7] : 0;
            j.keepMask = v.size() > 8 ? discrete(v[8], 1) : 0;
            j.keepUV = v.size() > 9 ? discrete(v[9], 1) : 0;
            if (v.size() > 10) {
                if (v.size() < 15) throw std::runtime_error("job.zvr 高级选项不完整");
                advanced(j.options, v[10], v[11], v[12], v[13], v[14]);
            }
            if (v.size()>15) {
                if (v.size()<28) throw std::runtime_error("job.zvr 1.0 参数不完整");
                production(j.settings,[&](size_t i){return double(v[15+i]);});
            }
            char t[64];
            snprintf(t, sizeof t, "zvr jobtxt=%g", v.size() > 5 ? double(v[5]) : -999.0);
            j.src = t;
            return j;
        }
        why = "格式号不对";
    } catch (std::exception& e) {
        why = e.what();
    }
    std::wstring txt = dir + L"job.txt";
    if (GetFileAttributesW(txt.c_str()) == INVALID_FILE_ATTRIBUTES) throw std::runtime_error("读不了 job.zvr（" + why + "），也没有 job.txt");
    Job j = readJobTxt(txt);
    j.src = "txt(zvr: " + why + ")";
    return j;
}

// 上一次减面 ZBrush 端的计时：插件在导入后用 VarSave 存成 zb_last.zvr，这里追加到 zb_times.txt 再删掉。
// zb_last.zvr：0 格式号 3 / 1 导出 / 2 计算（含等待）/ 3 导入合计 / 4 是否二次导入 / 5 合计 / 6 是否复制子工具 / 7 顶点色 /
// 8 百分比 / 9 job.txt 的 MemSaveToFile 返回值 / 10 第一次导入 / 11 第二次导入 / 12 减面编号（秒）
static void logZbTimes(const std::wstring& dir) {
    std::wstring p = dir + L"zb_last.zvr";
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    try {
        auto v = readZvr(p);
        if (v.size() >= 13 && v[0] == 3) {
            SYSTEMTIME t;
            GetLocalTime(&t);
            char line[512];
            snprintf(line, sizeof line,
                     "export=%.2f compute=%.2f import=%.2f import1=%.2f import2=%.2f reimport=%g total=%.2f copy=%g color=%g percent=%g "
                     "jobtxt=%g run=%.0f logged=%02d:%02d:%02d\r\n",
                     v[1], v[2], v[3], v[10], v[11], v[4], v[5], v[6], v[7], v[8], v[9], v[12], t.wHour, t.wMinute, t.wSecond);
            if (FILE* f = _wfopen((dir + L"zb_times.txt").c_str(), L"ab")) {
                fwrite(line, 1, strlen(line), f);
                fclose(f);
            }
        }
    } catch (std::exception&) {
    }
    DeleteFileW(p.c_str());
}

// ZBrush 插件调用：参数只有一个任务文件（job.zvr，旧插件是 job.txt），见 readJob。
// 有 C:\Users\Public\KMDecimate\keep_input 这个文件时，把输入另存为 work\last_in.GoZ（拿用户的真实模型调参用）。
// 同目录写 status.txt（1 成功，8 已取消，9 失败）、note.txt（给 ZBrush 显示的 UTF-8 消息），并追加 log.txt；
// 计算期间写 progress.bin（见 Monitor）。
static int runJob(const std::wstring& jobPath) {
    std::wstring dir = jobPath.substr(0, jobPath.find_last_of(L"\\/") + 1);
    logZbTimes(dir);
    kmd::gRemoved = 0;
    kmd::gCancel = false;
    Monitor mon(dir);
    auto finish = [&](const char* status, const std::string& note, const std::string& log) {
        mon.stop(); // 发布完成标志后不再写共享的进度文件
        writeAll(dir + L"note.txt", note);
        FILE* f = _wfopen((dir + L"log.txt").c_str(), L"ab");
        if (f) { fwrite(log.data(), 1, log.size(), f); fclose(f); }
        writeAll(dir + L"status.tmp", status);
        if (!MoveFileExW((dir+L"status.tmp").c_str(),(dir+L"status.txt").c_str(),MOVEFILE_REPLACE_EXISTING))
            writeAll(dir+L"status.txt", status);  // 最后写，ZBrush 一看到它就去读结果
    };
    const char* stage = "read_job";
    size_t inTris = 0;
    double logPercent = 0, logTarget = 0, logRunId = -1;
    size_t logPartTris = DecimateOptions{}.partTris;
    try {
        Job job = readJob(jobPath, dir);
        const std::wstring& in = job.in;
        const std::wstring& out = job.out;
        double percent = job.percent;
        logPercent = percent;
        logTarget = job.target;
        logRunId = job.runId;
        DecimateOptions o = job.options;
        amount(job.target);
        amount(job.percent);
        amount(job.detail);
        discrete(job.threads, 1024);
        o.fastExit = true;  // 减完写出结果就退出
        o.groupWeight = job.groups ? 10 : 0;
        o.maskWeight = job.keepMask ? 10.0 : 0.0;
        o.uvWeight = job.keepUV ? 10.0 : 0.0;
        o.threads = job.threads;
        logPartTris = o.partTris;
        double detail = job.detail;
        bool keepColor = detail > 0;
        if (keepColor) {
            // 1 → 0.3（0.3 版的取值），10 → 30，按对数均匀；见 README 的“颜色细节”表
            detail = std::clamp(detail, 1.0, 10.0);
            o.colorWeight = o.colorEdge = 0.3 * std::pow(10.0, (detail - 1) / 4.5);
        }
        if (GetFileAttributesW(L"C:\\Users\\Public\\KMDecimate\\keep_input") != INVALID_FILE_ATTRIBUTES)
            CopyFileW(in.c_str(), (dir + L"last_in.GoZ").c_str(), FALSE);

        stage = "load";
        auto t0 = kmd::Clock::now();
        Mesh m = loadMesh(in);
        double tLoad = kmd::secs(t0);
        inTris = m.nt();
        if (inTris == 0) throw std::runtime_error("导出的模型是空的");
        bool hadColor = !m.C.empty();
        bool hadMask = !m.M.empty();
        bool hadUV = !m.UV.empty();
        if (!keepColor) std::vector<uint32_t>().swap(m.C);  // 只按形状减，结果不带 Polypaint
        if (!job.keepMask) std::vector<uint16_t>().swap(m.M);
        if (!job.keepUV) std::vector<float>().swap(m.UV);
        stage = "preflight";
        if (percent>100) throw std::runtime_error("百分比越界");
        const auto& s=job.settings;
        const auto& b=s.batch;
        double estimate = preflight(m, o, s);
        if (b.stage) {
            stage="batch";
            size_t target=batch::step(dir,b,m);
            if (b.stage==1) {
                std::string row="batch_analysis="+std::to_string(b.id)+" ordinal="+std::to_string(b.ordinal)+
                    " triangles="+std::to_string(m.nt())+" budget="+std::to_string(b.budget)+"\r\n";
                finish("1","已分析子工具",row);
                return 0;
            }
            job.target=double(target);
            logTarget=job.target;
        }
        logPartTris = o.partTris;
        if (kmd::gCancel) throw kmd::Cancelled();
        o.targetTris = job.target > 0 ? size_t(job.target) : size_t(std::max(4.0, inTris * percent / 100));
        mon.toRemove = inTris > o.targetTris ? inTris - o.targetTris : 1;
        mon.stage = 1;
        stage = "decimate";
        DecimateStats st;
        auto t1 = kmd::Clock::now();
        pipeline::Results result;
        Mesh r = pipeline::run(std::move(m), o, st, s, result, out, true);
        double tDec = kmd::secs(t1);
        if (kmd::gCancel) throw kmd::Cancelled();
        mon.stage = 2;
        stage = "save";
        auto t2 = kmd::Clock::now();
        saveMesh(out, r);
        double tSave = kmd::secs(t2);
        double peakMiB = peakCommitMiB();
        char note[768], log[1536];
        snprintf(note, sizeof note, "KM减面大王：%zu → %zu 面（%zu 点），计算 %.2f 秒（读 %.2f，写 %.2f，%d 线程）%s%s%s", inTris, r.nt(), r.nv(),
                 tDec, tLoad, tSave, st.threads,
                 !hadColor ? "" : keepColor ? "，保留了顶点色" : "，去掉了顶点色",
                 hadMask && job.keepMask ? "，保留了遮罩" : "",
                 hadUV && job.keepUV ? "，保留了 UV" : "");
        std::string extra;
        if (s.wall>0) extra += "，薄壁锁点 "+std::to_string(result.locked);
        if (s.surface>0) extra += "，采样最大误差 "+std::to_string(result.measured)+" mm";
        if (s.repair) extra += "，已清理 "+std::to_string(result.cleaned)+" 面";
        if (s.repair || s.audit) extra += "，网格检测详见 log.txt";
        if (s.lod()) extra += "，LOD "+std::to_string(result.levels)+" 级，见 work\\LOD";
        if (r.nt() > o.targetTris + 1) extra += "，保护限制下未达到目标面数";
        if (o.gpu) extra += (st.gpuCalls || result.backend=="OpenCL") ? "，已使用 GPU 辅助计算" : "，GPU 未启用，使用 CPU";
        snprintf(log, sizeof log,
                 "%s percent=%g groups=%d color=%g had_color=%d mask=%d uv=%d in_tris=%zu out_tris=%zu load=%.3f decimate=%.3f save=%.3f passes=%zu threads=%d part=%zu peak_commit_mib=%.0f target=%.0f run=%.0f job=%s preset=%d protect=%d max_error=%.9g max_travel=%.9g estimate_mib=%.0f budget_mib=%.0f gpu_calls=%d gpu_s=%.4f device=%s\r\n",
                 toUtf8(in).c_str(), percent, o.groupWeight > 0, keepColor ? detail : 0.0, hadColor,
                 hadMask && job.keepMask ? 1 : 0, hadUV && job.keepUV ? 1 : 0,
                 inTris, r.nt(), tLoad, tDec, tSave, st.passes.size(),
                 st.threads, o.partTris, peakMiB, job.target, job.runId, job.src.c_str(),
                 o.preset, o.features(), o.maxError, st.maxTravel, estimate, o.memoryMiB, st.gpuCalls, st.gpuTime, st.gpuStatus.c_str());
        std::string row(log);
        if(row.ends_with("\r\n")) row.resize(row.size()-2);
        row+=" batch="+std::to_string(b.id)+" ordinal="+std::to_string(b.ordinal)+
             " mm_per_unit="+std::to_string(s.scale)+" wall_mm="+std::to_string(s.wall)+
             " tolerance_mm="+std::to_string(s.surface)+result.fields()+passLog(st)+"\r\n";
        finish("1", std::string(note) + extra, row);
        return 0;
    } catch (kmd::Cancelled&) {
        char log[256];
        snprintf(log, sizeof log, "cancelled stage=%s in_tris=%zu peak_commit_mib=%.0f run=%.0f\r\n", stage, inTris, peakCommitMiB(), logRunId);
        finish("8", "KM减面大王：已取消（按了 Esc），模型没有改动。", log);
        return 3;
    } catch (std::bad_alloc&) {
        double phys = -1, page = -1;
        systemAvailMiB(phys, page);
        char log[512];
        snprintf(log, sizeof log,
                 "KM减面大王出错：std::bad_alloc stage=%s in_tris=%zu percent=%g target=%.0f part=%zu peak_commit_mib=%.0f avail_phys_mib=%.0f avail_page_mib=%.0f run=%.0f\r\n",
                 stage, inTris, logPercent, logTarget, logPartTris, peakCommitMiB(), phys, page, logRunId);
        finish("9", "KM减面大王出错：内存不足（std::bad_alloc）。可先关闭占用内存的程序、清理历史记录或关闭“保留原物体”后重试。", log);
        return 2;
    } catch (std::exception& e) {
        double phys = -1, page = -1;
        systemAvailMiB(phys, page);
        std::string msg = std::string("KM减面大王出错：") + e.what();
        char log[768];
        snprintf(log, sizeof log,
                 "%s stage=%s in_tris=%zu percent=%g target=%.0f part=%zu peak_commit_mib=%.0f avail_phys_mib=%.0f avail_page_mib=%.0f run=%.0f\r\n",
                 msg.c_str(), stage, inTris, logPercent, logTarget, logPartTris, peakCommitMiB(), phys, page, logRunId);
        finish("9", msg, log);
        return 2;
    }
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
    // 版本查询与插件的“检查更新”入口
    if (argc == 2 && std::wstring(argv[1]) == L"--version") { printf("KMDecimate %s\n", version); return 0; }
    if (argc == 2) {
        std::wstring a = argv[1];
        if (a.size() >= 10 && _wcsicmp(a.c_str() + a.size() - 10, L"update.zvr") == 0) {
            std::vector<float> v;
            try { v = readZvr(a); } catch (std::exception&) {}
            return kmupd::checkUpdate(a, v);
        }
    }
    if (argc == 2 && (lowerExt(argv[1]) == L".txt" || lowerExt(argv[1]) == L".zvr")) return runJob(argv[1]);
    if (argc < 3 || argc % 2 == 0) { usage(); return 1; }
    std::wstring inPath = argv[1], outPath = argv[2];
    double percent = 10, tris = 0, verts = 0;
    pipeline::Settings s;
    bool specificTarget=false;
    DecimateOptions o;
    o.fastExit = true;  // 命令行减完写出结果就退出
    try {
        for (int i = 3; i + 1 < argc; i += 2) {
            std::wstring k = argv[i];
            if (k==L"--cache") {
                s.cache=argv[i+1];
                if(lowerExt(s.cache)!=L".kmc") throw std::runtime_error("缓存请使用 .kmc 后缀");
                continue;
            }
            if (k==L"--lod") {
                std::wstring list=argv[i+1];
                if (list.empty() || list.back()==L',') throw std::runtime_error("LOD 需要百分比列表");
                std::wistringstream in(list);
                std::wstring token;
                while(std::getline(in,token,L',')) {
                    wchar_t* tail=nullptr;
                    double p=wcstod(token.c_str(),&tail);
                    if (*tail || !(p>0 && p<=100)) throw std::runtime_error("LOD 百分比无效");
                    s.percentages.push_back(p);
                }
                continue;
            }
            if (k==L"--percent" || k==L"--tris" || k==L"--verts") specificTarget=true;
            wchar_t* end;
            double v = wcstod(argv[i + 1], &end);
            if (end == argv[i+1] || *end || !std::isfinite(v)) throw std::runtime_error("参数必须是有效数字");
            amount(v);
            if (k == L"--percent") percent = v;
            else if (k == L"--tris") tris = v;
            else if (k == L"--verts") verts = v;
            else if (k == L"--threads") o.threads = discrete(v, 1024);
            else if (k == L"--chunks") o.chunksPerThread = std::max(1, discrete(v, 4096));
            else if (k == L"--part") o.partTris = size_t(v);
            else if (k == L"--slack") o.slack = v;
            else if (k == L"--keep") o.keep = v;
            else if (k == L"--seam") o.seamShare = v;
            else if (k == L"--border") o.borderWeight = v;
            else if (k == L"--groups") o.groupWeight = v;
            else if (k == L"--color") o.colorWeight = v;
            else if (k == L"--coloredge") o.colorEdge = v;
            else if (k == L"--mask") o.maskWeight = v;
            else if (k == L"--uv") o.uvWeight = v;
            else if (k == L"--preset") o.preset = discrete(v, 2);
            else if (k == L"--protect") o.protect = discrete(v, 15);
            else if (k == L"--max-error") o.maxError = v;
            else if (k == L"--gpu") o.gpu = discrete(v, 1) != 0;
            else if (k == L"--memory-mib") o.memoryMiB = v;
            else if (k == L"--mm-per-unit") s.scale = v;
            else if (k == L"--wall-mm") s.wall = v;
            else if (k == L"--surface-mm") s.surface = v;
            else if (k == L"--contour") s.contour = discrete(v,1);
            else if (k == L"--simd") s.simd = discrete(v,1);
            else if (k == L"--audit") s.audit = discrete(v,1);
            else if (k == L"--repair") s.repair = discrete(v,1);
            else { usage(); return 1; }
        }
        if (percent > 100 || verts > UINT32_MAX || tris > UINT32_MAX || o.keep > 1 || o.slack > 1)
            throw std::runtime_error("参数超出允许范围");
        namespace fs=std::filesystem;
        auto checkDestination=[&](const fs::path& f){
            if (fs::exists(f) && fs::equivalent(inPath,f))
                throw std::runtime_error("请指定不同于输入文件的输出路径");
        };
        if (lowerExt(outPath)!=L".goz" && lowerExt(outPath)!=L".obj")
            throw std::runtime_error("输出文件应为 .obj 或 .GoZ");
        checkDestination(outPath);
        if (!s.cache.empty()) checkDestination(s.cache);
        fs::path base(outPath);
        for(size_t i=1;i<s.percentages.size();i++)
            checkDestination(base.parent_path()/(base.stem().wstring()+L"_lod"+std::to_wstring(i)+base.extension().wstring()));
        auto t0 = kmd::Clock::now();
        Mesh m = loadMesh(inPath);
        double tLoad = kmd::secs(t0);
        size_t inTris = m.nt(), inVerts = m.nv();
        double estimate = preflight(m, o, s);
        if (!s.percentages.empty()) {
            if(specificTarget) throw std::runtime_error("使用 --lod 时不要额外指定单一面数");
            percent=*std::min_element(s.percentages.begin(),s.percentages.end());
        }
        if (verts > 0) o.targetTris = size_t(inTris * (verts / std::max<size_t>(1, inVerts)));
        else if (tris > 0) o.targetTris = size_t(tris);
        else o.targetTris = size_t(inTris * percent / 100);
        printf("读入 %s：%zu 顶点，%zu 三角形%s%s%s%s，%.3f 秒\n", toUtf8(inPath).c_str(), inVerts, inTris,
               m.C.empty() ? "" : "，有 Polypaint", m.M.empty() ? "" : "，有遮罩", m.UV.empty() ? "" : "，有 UV", m.G.empty() ? "" : "，有组", tLoad);
        DecimateStats st;
        auto t1 = kmd::Clock::now();
        pipeline::Results result;
        Mesh r = pipeline::run(std::move(m), o, st, s, result, outPath, false);
        double tDec = kmd::secs(t1);
        auto t2 = kmd::Clock::now();
        saveMesh(outPath, r);
        double tSave = kmd::secs(t2);
        double peakMiB = peakCommitMiB();
        printf("减面（%d 线程）：%.3f 秒，其中准备 %.3f，峰值提交内存 %.0f MiB\n", st.threads, tDec, st.setup, peakMiB);
        for (size_t i = 0; i < st.passes.size(); i++) {
            auto& p = st.passes[i];
            printf("  第%zu遍 %zu→%zu 面：%.3f 秒（%zu 块，最大块 %zu，细分 %zu 块，接缝点 %zu，%d 轮，切块 %.3f，建堆 %.3f，合并 %.3f）\n", i + 1, p.fromTris, p.goal, p.time,
                   p.parts, p.maxPart, p.refined, p.seamVerts, p.rounds, p.cut, p.build, p.merge);
        }
        printf("OPTIONS preset=%d protect=%d max_error=%.12g max_travel=%.12g part=%zu estimate_mib=%.1f gpu_calls=%d gpu_s=%.4f device=%s\n",
               o.preset, o.features(), o.maxError, st.maxTravel, o.partTris, estimate, st.gpuCalls, st.gpuTime, st.gpuStatus.c_str());
        printf("CHECK mm_per_unit=%.9g%s\n",s.scale,result.fields().c_str());
        printf("结果：%zu 顶点，%zu 三角形（目标 %zu）\n写出 %s：%.3f 秒\n", r.nv(), r.nt(), o.targetTris, toUtf8(outPath).c_str(), tSave);
        printf("TIMING load=%.3f decimate=%.3f save=%.3f in_tris=%zu out_tris=%zu out_verts=%zu passes=%zu peak_commit_mib=%.1f\n",
               tLoad, tDec, tSave, inTris, r.nt(), r.nv(), st.passes.size(), peakMiB);
    } catch (std::exception& e) {
        printf("出错：%s\n", e.what());
        return 2;
    }
    return 0;
}
