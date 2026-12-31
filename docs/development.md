# 构建、测试与命令行

[返回首页](../README.md) · [算法笔记](legacy.md#算法与架构) · [安装与使用](../src/installer/使用说明.txt)

除 ZBrush 插件外，仓库还提供完整的命令行工具链，可用于离线评测、渲染对比与自动化测试。

## 1. 文件结构

| 路径 | 说明 |
|---|---|
| [src/decimate.h](../src/decimate.h) | 多线程分块 QEM 减面核心（`QuadricF`、`PartVert` AoS、Polypaint / Mask16 / UV / Polygroup 约束） |
| [src/pipeline.h](../src/pipeline.h) · [src/batch.h](../src/batch.h) | 减面流程、批量分析与面数分配 |
| [src/spatial.h](../src/spatial.h) · [src/contour.h](../src/contour.h) | 几何查询、表面误差与轮廓保护 |
| [src/lod.h](../src/lod.h) · [src/gpu.h](../src/gpu.h) | 渐进式 LOD 与可选的 OpenCL 计算 |
| [src/meshio.h](../src/meshio.h) | `GoZ`（含 `Points` / `Faces` / `UV4` / `Mask16` / `MRGB` / `Groups`）、`OBJ`（含 `vt`、`#MRGB`、`g`）、二进制 `STL` 高速流式读写 |
| [src/kmdec.cpp](../src/kmdec.cpp) | CLI 主程序 `kmdec.exe` 与 ZBrush 后台工作进程 `KMDecimate.exe`（含 `progress.bin` 心跳与 Esc 监听） |
| [src/update.h](../src/update.h) | WinHTTP 检查 GitHub Latest Release 更新 |
| [src/meshdiff.cpp](../src/meshdiff.cpp) | 双向表面距离（Mean / RMS / P99 / Hausdorff）、顶点色误差测量与同色阶误差热力图导出 |
| [src/meshshot.cpp](../src/meshshot.cpp) | 零依赖正交软件渲染器（支持 Polypaint、三角形/四边形线框叠加、`--crop` 对齐裁切、`--focus` 焦点放大，直接输出 PNG） |
| [src/meshgen.cpp](../src/meshgen.cpp) | 测试网格生成工具（中点细分 + 多频法向雕刻起伏 + 模拟眼睛/描线硬边 Polypaint） |
| [src/zbrush/KMDecimate.txt](../src/zbrush/KMDecimate.txt) | ZBrush 2024 / 2026 插件源码（纯 ASCII ZScript，配合 [lang_zh.tsv](../src/zbrush/lang_zh.tsv) 生成中文二进制语言包） |
| [src/installer/install.ps1](../src/installer/install.ps1) | 自动探测 ZBrush 2024 / 2026 目录的安装与卸载脚本（含旧版备份与 `Program Files` 权限配置） |
| [tools/package.py](../tools/package.py) | ZScript 静态检查、语言包构建、本机安装（`--install`）与发布包打包（`--zip`） |
| [tools/test_decimate.py](../tools/test_decimate.py) | 基础离线回归测试（无需启动 ZBrush） |

---

## 2. 从源码构建与测试

环境要求：Windows 10/11 64 位，[WinLibs MinGW-w64](https://winlibs.com/) `g++`（支持 C++20）与 Python 3.8+。

```powershell
# 1. 编译全部可执行文件到 bin\（静态链接，x86-64-v2 通用指令集）
powershell -ExecutionPolicy Bypass -File .\build.ps1

# 要复现 1.1 性能测试，使用下面这条命令替代上面的普通编译
powershell -ExecutionPolicy Bypass -File .\build.ps1 -ProfileGuided

# 2. 运行离线自动化回归测试（含 ZScript 静态语法检查）
py -3 -X utf8 tools\test_decimate.py
foreach ($suite in 'quality','release','spatial','panel','lod','gpu') {
    py -3 -X utf8 "tools\test_$suite.py"
    if ($LASTEXITCODE) { throw $suite }
}

# 3. 可选，关闭 ZBrush 后安装到本机 ZBrush 目录
py -3 -X utf8 tools\package.py --install

# 4. 生成可分发给用户的 ZIP 安装包（输出到 dist\）
py -3 -X utf8 tools\package.py --zip
```

### 1.1 性能构建

`-ProfileGuided` 需要 PATH 中的 Python 3（命令名 `python`）以及支持 GCC PGO 的 WinLibs。脚本通过 `tools/train_worker.py` 生成小型网格，分别训练带顶点色、纯几何、包含遮罩和 UV 的任务。各次构建的计数器隔离在 `bin/profile-*`，训练不读取用户项目。命令行和插件进程链接同一个目标文件，保持 x86-64-v2 兼容。不要添加 `-ffast-math`，以免影响误差、有限数值和拓扑判断。

插件成功日志新增 `version`、`setup_s` 和每遍的 `pass1`、`pass2` 等。每遍的逗号分隔字段依次为输入三角面数、目标三角面数、分块数、最大块面数、接缝顶点数、轮数、切块秒数、建堆秒数、遍内其余秒数、合并秒数。遍内其余秒数用本遍计时扣除切块和建堆估算。总核心耗时以 `decimate` 为准。

参见 [同机测试记录和复现步骤](../benchmarks/2026-12-31-v1.1-i7-11700kf/README.md)。

---

## 3. 命令行单独调用示例

```powershell
# 按百分比减面（同时保留顶点色、遮罩、UV 和组边界）
.\bin\kmdec.exe input.GoZ output.GoZ --percent 10 --color 10 --coloredge 10 --mask 10 --uv 10 --groups 10

# 以毫米设置薄壁和采样误差阈值。此例假设每单位 2 毫米
.\bin\kmdec.exe input.GoZ result.GoZ --percent 10 --mm-per-unit 2 --wall-mm 0.8 --surface-mm 0.05 --audit 1

# 三个 LOD 共用一条折叠序列。最后一级写入 result.GoZ
.\bin\kmdec.exe input.GoZ result.GoZ --lod 50,25,10 --cache levels.kmc --uv 10

# 按目标三角形数减面（--threads 1 可跑单线程全局堆对照组）
.\bin\kmdec.exe input.obj output.obj --tris 150000 --uv 10

# 测量减面前后的双向几何误差与顶点色误差，并输出误差热力图模型
.\bin\meshdiff.exe input.GoZ output.GoZ heat.obj

# 正交渲染带顶点色和线框的 PNG 对比图
.\bin\meshshot.exe output.GoZ shot.png --view -z --flipy 1 --wire 1 --size 1200
```
