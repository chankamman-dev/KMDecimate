<p align="center">
  <img src="assets/hero_banner.svg" width="100%" alt="KMDecimate 1.1.0 · KM 减面大王，适用于 Windows x64 上的 ZBrush 2024 / 2026" />
</p>

<p align="center">
  <strong>高模减面，可保留顶点色、遮罩、UV 和组边界。</strong><br>
  按子工具分配面数，一次生成多级 LOD。
</p>

<p align="center">
  <a href="https://github.com/chankamman-dev/KMDecimate/releases/download/v1.1.0/KMDecimate_1.1.0_20261231.zip"><img src="assets/download.svg" width="288" alt="下载 KMDecimate 1.1.0 Windows 安装包（ZIP）" /></a>
</p>

<p align="center">
  <a href="#快速上手">快速上手</a> · <a href="#减面效果">效果对比</a> · <a href="#性能实测">跑分</a> · <a href="https://github.com/chankamman-dev/KMDecimate/releases/tag/v1.1.0">发行说明</a> · <a href="docs/development.md">开发文档</a>
</p>

**1.1.0 更新**　优化了邻面访问、候选边计算和建堆，保留原有几何与颜色保护规则。面板可折叠显示细节保护、精度检测和重拓扑设置。[查看实测与复现步骤](benchmarks/2026-12-31-v1.1-i7-11700kf/README.md)

## 减面效果

**3401 万面 → 约 170 万面**　这组[旧版对照图](docs/legacy.md#视觉效果对比)从左到右依次为原模型和保留 5% 时的「颜色细节」**1、5、8、10** 档。

<img src="assets/real_eye_5pct.png" width="100%" alt="角色眼部 Polypaint 放大对比，原模型与颜色细节 1、5、8、10 档的睫毛、瞳孔高光和虹膜" />

先看瞳孔里的白色高光，再看上眼睑的黑色描线。默认 **8 档**会让这些颜色交界处多留一些三角面。更在意形体时，可以调低档位，把面数留给曲面转折。

<details>
<summary><strong>展开线框对比</strong>　看三角面怎样分布在颜色边缘</summary>

下图取自另一组旧版测试，300 万面模型同样保留 5%。从左到右依次为原模型、忽略颜色、颜色细节 1、5、10 档。注意虹膜边缘和右侧红线附近的网格密度。

<img src="assets/eye_5pct_wire.png" width="100%" alt="线框对比，颜色权重越高，虹膜和红线边缘的三角面越密集" />

</details>

## 快速上手

1. **安装**　保存工程并关闭 ZBrush。完整解压 [Windows 10 / 11 x64 安装包](https://github.com/chankamman-dev/KMDecimate/releases/download/v1.1.0/KMDecimate_1.1.0_20261231.zip)，双击 `安装.bat`，按编号选择 ZBrush 目录。升级时会自动备份旧版。
2. **试减**　启动 ZBrush，选中一个可编辑的 PolyMesh3D 子工具，打开 **Zplugin → KM Decimate**。开启「保留原物体」，把「保留百分比」设为 **10**，选择 **预设 1**，点击「减面」。
3. **对比**　在原物体下方找到副本，切换显隐检查轮廓和细节。需要贴图时，减面前记得打开「保留 UV」，默认关闭。

> [!IMPORTANT]
> 关闭「保留原物体」后，减面成功时会删除当前子工具的低细分级并原地回导。同一台电脑一次只运行一个减面任务。

<details>
<summary>安装包校验、找不到面板与卸载</summary>

- 安装包未签名。请从 [GitHub Releases](https://github.com/chankamman-dev/KMDecimate/releases) 下载。1.1.0 ZIP 的 SHA-256 为 `2b29309d1c9f064c31aeff8d29019adda345f29644afd9c732e248b665efe99b`。
- 手动选择 ZBrush 2026 路径时，选择包含 `ZStartup` 的资源目录。
- 首次启动未出现面板时，先保存工程，再用 **ZScript → Load** 加载 `ZStartup\ZPlugs64\KMDecimate.txt`。这会清空画布，可从 Tool 面板重新选取模型。
- 卸载时关闭 ZBrush，双击安装包中的 `卸载.bat`。

</details>

## 按任务选择设置

| 想做什么 | 建议从这里开始 |
| --- | --- |
| 保留五官或硬表面棱线 | **预设 1** 会保护曲率和锐边。处理发片、衣边时可加开「保护薄片」。 |
| 给整套角色分配 300 万面 | 选中脸部，把「当前子工具权重」设为 **2**，「批量总面数 (万)」设为 **300**，再批量减面。插件会分析几何和颜色，优先给脸部分配面数。 |
| 准备 3D 打印 | 选 **预设 2**，按已知尺寸校准「每单位毫米数」，再设薄壁阈值。打开「网格检查」，打印前核对壁厚、封闭性和自交。 |
| 控制表面误差 | 关闭 LOD，校准比例后设置「表面误差 (mm)」。双向采样超限会增加面数重试，采样仍可能遗漏局部细节。 |
| 生成多级 LOD | 把「表面误差 (mm)」设为 **0**，选择 **2–5 级**。最粗一级回导到 ZBrush，其余级别也会保存为 GoZ。 |
| 重新布线并恢复雕刻细节 | 使用「重拓扑并投射」，先预减面，再调用 ZRemesher，逐级细分并投射细节。 |

保护条件可能使最终面数高于目标。更多设置见[中文使用说明](src/installer/使用说明.txt)。

> [!NOTE]
> LOD 模型与缓存保存在 `C:\Users\Public\KMDecimate\work\LOD`，其他本机账户可能有读取权限。请将需要保留的模型另存到工程目录。

## 性能实测

### 1.1.0 与 1.0.0

**核心耗时合计减少 6.4%，含文件读写的进程耗时合计减少 5.5%。** 在 i7-11700KF 上使用 16 线程，顶点色细节设为 10 档。三组合成模型分别保留 20% 和 10%，每版每组预热后交替测试 6 次，各组取中位数后相加。计时不含 ZBrush 导出与回导。

![1.0 与 1.1 核心耗时对照](benchmarks/2026-12-31-v1.1-i7-11700kf/KMDecimate-1.0-vs-1.1.png)

两版的表面 RMS 误差中位数相对差异最大约 0.05%，RGB 平均误差中位数相对差异最大约 0.23%。[完整报告、局部偏差复测与数据](benchmarks/2026-12-31-v1.1-i7-11700kf/README.md)

### 1.0.0 与 0.4.0

**3401 万三角面，保留 5%**　与 0.4.0 相比，1.0.0 的核心用时从 **6.186 秒**降至 **4.965 秒**，峰值提交内存减少约 **1.71 GiB**。

<img src="assets/benchmark-34m.svg" width="100%" alt="相同输入下核心用时减少 19.7%，峰值提交内存从 6551 MiB 降至 4798 MiB，减少 26.8%" />

Windows · i7-13700KF · 24 线程 · CPU 标准模式。两个版本交替运行，各取 3 次的中位数。用时仅计核心计算，不含文件读写和 ZBrush 导出、回导。

<details>
<summary><strong>完整数据与误差</strong>　300 万至 1.02 亿三角面</summary>

两版均使用 `--percent 5 --color 30 --coloredge 30`。内存列为进程峰值提交内存。

| 输入三角面 | 0.4.0 用时 | 1.0.0 用时 | 0.4.0 内存 | 1.0.0 内存 |
| ---: | ---: | ---: | ---: | ---: |
| 3,000,736 | 0.382 s | 0.372 s | 576 MiB | 426 MiB |
| 34,008,820 | 6.186 s | 4.965 s | 6,551 MiB | 4,798 MiB |
| 48,011,776 | 5.112 s | 4.420 s | 8,756 MiB | 6,565 MiB |
| 102,026,460 | 14.426 s | 13.404 s | 19,360 MiB | 14,227 MiB |

最后一组由三份错开放置的 3401 万面模型构成。对 3401 万面样本每版最后一次输出做 20 万点双向采样，表面距离 RMS 从 8.93×10⁻⁴ 变为 9.01×10⁻⁴ 个模型单位，RGB 平均误差从 0.220 变为 0.211。

模型、线程调度和保护选项都会影响结果。OpenCL 仍为实验选项，默认关闭。ZBrush 2024 和 2026 内的完整导出、批量回导与界面交互仍待全面验证。

</details>

---

[构建、测试与命令行](docs/development.md)　·　[旧版与 Decimation Master 对比](docs/legacy.md)　·　[反馈问题](https://github.com/chankamman-dev/KMDecimate/issues)

排查问题时可查看 `C:\Users\Public\KMDecimate\work\log.txt`。提交反馈前请移除私人路径和模型名。
