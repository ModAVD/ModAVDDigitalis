# Digitalis ARM64 CPU 基准 v1

[English](README.en.md) · [四批实测和完整记录](https://github.com/ModAVD/ModAVDDigitalis/issues/105) · [下载复测包](https://raw.githubusercontent.com/3265204/ModAVDDigitalis/fecf3a955d53c0dbb2cb1775afc4d582bdc77724/Digitalis-rerun-v1.zip)

一次运行即可在同一台机器上测试 Google 官方转译和最近两个正式版，生成离线可视化表格、原始数据与 GitHub Issue 文稿。所有发布操作均由使用者在审查后自行决定。脚本不会推送、发 Issue 或上传测试结果。

## 选择运行方式

- **直接复测**。解压上方的复测包，在 `bench.py` 旁边打开终端。包内的 `M1-summary.json` 是首批 9950X3D 参考。在下方命令末尾加上 `--reference M1-summary.json` 就能同时生成含历史对照的 `comparison/update.md`。
- **从仓库运行**。仓库只放源码和输入清单。进入 `bench/arm64-v1`，运行 `python -B prepare.py "<复测包.zip>"` 一次。也可使用 [标准测试包](https://raw.githubusercontent.com/3265204/ModAVDDigitalis/fecf3a955d53c0dbb2cb1775afc4d582bdc77724/Digitalis-bench-v1.zip)。脚本先核对整个 ZIP 的 SHA-256，再提取 14 个测试程序和两份软件参考，不执行包内脚本。若要使用 M1 摘要，指定它的实际路径。也可以[自行编译](provenance/README.md)。
- **离线验证**。准备好测试输入后，执行 `python -B -I -X utf8 -m unittest discover -s . -v`。不需要 SDK 或正在运行的实例。复核归档请用下文的 `verify` 命令。

## 先跑最近两个版本

解压到可写目录，在 `bench.py` 所在目录打开终端。建议接通电源，关闭其他模拟器和占用 CPU 的工作，保持电源设置一致。以下两个路径仅为示例，替换为实际 ModAVD 安装根目录。

Windows x64 可在 PowerShell 运行

```powershell
python -B bench.py run --root "D:\ModAVD"
```

Linux x86_64 可运行

```sh
python3 -B bench.py run --root "/path/to/ModAVD"
```

已配置 `MODAVD_ROOT` 环境变量时，只需运行 `python -B bench.py run`。完成后打开新建的 `digitalis-日期-时间/report.html`。页面可切换版本、排序、查看 19 项热力表、比较两版耗时、导入另一台机器的 `summary.json` 及导出当前表格。新机器的归档内容在 `comment.md`，复核后可贴到同一条 Issue 下，并附上自动生成的 `Digitalis-v1-*.zip`。首帖使用 `issue.md`。

### 准备条件

- Python 3.11 或更高版本，只使用标准库。Android 测试程序和 QEMU 软件参考已随包提供，不需要在跑分机上安装编译器或 QEMU。
- 支持硬件虚拟化的 x86_64 机器，以及可正常启动 Android 17 的 ModAVD CLI、Next 引擎、KernelSU 客体组件、platform-tools 和 Google Play x86_64 的 API 37 镜像。标准路径为 `sdk/emulator/engine-next` 和 `sdk/system-images/android-37.0/google_apis_playstore/x86_64`。另装 SDK 可指定 `--sdk "<SDK 目录>"`。
- 使用新的输出目录，放在 SDK 之外，路径尽量短，避免非 ASCII 字符。工作目录需容纳系统镜像副本、模拟器和可增长的 16 GiB 数据盘。建议预留 25 GiB，实际占用取决于写时复制和稀疏文件支持。
- 默认从 [GitHub 正式版](https://github.com/ModAVD/ModAVDDigitalis/releases) 获取标签和包的 SHA-256。按数值版本号选最新两版，排除草稿和预发布。若系统已有 GitHub CLI，直连失败时可自动尝试 `gh`。发布包缓存默认在用户主目录下的 `.cache/modavd-bench/releases`。
- 本次实测为 Linux KVM。Windows 分支按 ModAVD 的 CLI 和目录结构编写，尚未在 Windows 或十代 i7 实机完成测量。两种系统使用相同 Android 二进制和比对规则，脚本在无法确认配置时会中止。
- 每个方案包含 3 次有效冷启动。默认共 9 次，完整的 12 个方案共 36 次。CoreMark 在较慢 CPU 上耗时会增加。建议每一批都在没有其他高负载的时间连续跑完。

## 候选包、指定版本及完整复现

以下命令用 `python` 指代 Python 3.11+。每次选择不同的输出目录，省略 `--out` 时自动按日期时间命名。

| 需求 | 命令 |
| --- | --- |
| 候选 ZIP 与最近正式版 | `python -B bench.py run --root "<根目录>" --new "<候选组件.zip>"` |
| 一次完成新机跑分和历史对照 | `python -B bench.py run --root "<根目录>" --reference "<历史批次的 summary.json>"` |
| 固定为 v1.2.4、v1.2.5 | `python -B bench.py run --root "<根目录>" --versions v1.2.4 v1.2.5` |
| 追加上游官方发布包 | `python -B bench.py run --root "<根目录>" --upstream` |
| 本次九个正式版及两份上游对照 | `python -B bench.py run --root "<根目录>" --locked --all --upstream --pinned "<上游同源.tar.gz>"` |
| 离线读取指定目录内的发布包 | `python -B bench.py run --root "<根目录>" --offline --cache "<压缩包目录>"` |
| 离线复核已有的结果 | `python -B bench.py verify "<结果目录>"` |
| 从 Issue 记录包还原和复算 | `python -B bench.py verify "<Digitalis-v1-记录包.zip>" --out "<新目录>"` |
| 对比多台机器或多次测量 | `python -B bench.py compare "<结果目录 A>" "<结果目录 B>" --out "<新的对照目录>"` |

- 官转在所有测量中固定保留。指定版本按旧到新排列，末两项作为新旧对照。`--new` 使用已信任的本地组件 ZIP，格式与 Release 或 CI 的 `modavd-digitalis-unpinned` 附件相同。未指定正式版本时自动加入最近一个正式版。候选包用其文件清单摘要标识，即使版本字段相同也能辨认。
- `--all` 取全部正式版，`--locked` 使用随包的 [versions.json](versions.json) 固定列表。`--offline` 隐含 `--locked` 且不联网拉取组件。没有 v1.2.1 正式发布包，本次从 v1.2.0 直接到 v1.2.2。
- `--upstream` 采用上游公开包 5d66dd11。`--pinned` 加入同源、未打 ModAVD 补丁的 29380704 归档，要求系统文件与 [重建清单](provenance/upstream.sha256) 相同。制作方法见 [构建与来源](provenance/README.md)。
- Linux 可加 `--cpus 8-15,24-31` 限制宿主 CPU。这个示例仅对应本次 9950X3D 上的一个核心组。十代 i7 上直接省略此参数，避免误用另一台机器的逻辑核编号。

## 在十代 i7 或其他机器上追加记录

最短流程是把基准机的 `summary.json` 带到新机，给 `run` 追加 `--reference "<历史批次的 summary.json>"`。脚本会先检查这份摘要，再进行正常采集。完成后打开 `comparison/report.html`，审查 `comparison/update.md` 即可用它追加一条含本机结果及历史对照的评论。原始记录包始终只包含本次采集，历史记录独立留存。也可以按下面的步骤手动比较。

1. 用同一份脚本在新机器上重新测官转和目标版本。如果两台机器复测时间不同，用 `--versions` 固定相同的版本号。
2. 打开第一份 `report.html`，点“导入对照”，选择另一份 `summary.json`。也可用 `compare` 命令，参数既可为结果目录，也可为 JSON。首份报告固定为 M1。网页整份运行在本机，无需服务器。
3. 查看三组互补指标。**相对官转**在每台机器上都以本机官转为 100%。**转译效率**为该版本的 ARM64 吞吐除以同轮 x86_64 原生吞吐。**同组件对 M1** 按每项 M1 耗时除以当前耗时，再取几何平均，反映同一组件的绝对吞吐比。两台机器都得到 140% 并不意味着每秒完成的工作量相同。
4. 使用新运行生成的 `comment.md` 追加记录。需要跨机表时使用 `compare` 产生的 `comment.md` 和 `comparison.csv`。保留测试批次、CPU、亲和性、电源策略、镜像和模拟器版本，避免把镜像、虚拟化或调度变化归因于 CPU 型号。

比较工具要求测试标准、程序与软件参考摘要相同。同组件绝对吞吐比还要求版本、实际转译库、ARM64 运行器及组件清单相符。未测、缺失或不具可比性的对照显示为“—”。若两个客体提供的 AVX2 或 FMA 特性不同，请结合“测试环境”页解读原生对照。只有报告摘要时能检查内部计算一致性，要独立复核实测需保留原始文件和完整性清单。

## 计分与正确率

- **环境**。脚本只从指定安装读取 CLI 和 SDK，在输出目录内建立独立副本、端口和一个空白实例。固定 4 vCPU、4 GiB 内存、16 GiB 数据盘、1280 × 720、240 dpi、60 Hz。无头冷启动，不加载快照和执行桥。每次就绪后等待 10 秒。计时进程在客体内以 `taskset 4` 固定到 vCPU 2。
- **采样**。新旧版本交错、反向、轮换起点，共三轮。每个二进制每轮 4 对 ARM64 与 x86_64 进程交替执行。每进程 10 次，前 2 次只做预热和校验，后 8 次参与计时。每项先对进程内 8 次耗时取中位数，再对 12 个进程取中位数。每项 96 次有效计时，另有 24 次预热。三轮百分比只用于查看波动。
- **综合速度**。19 项覆盖游戏计算、整数与浮点、像素处理、压缩解压、文件名匹配、整数解码、寻路、链表和状态机。单项比值为 Google ARM64 耗时除以目标耗时。总分为 19 个比值的等权几何平均乘 100%。例如 140% 表示吞吐提高 40%。同轮转译效率的分子耗时换成配对原生耗时。原生行取官转组直接运行的 x86_64 程序。原生不支持 FMA 时，原生与效率只取 18 项，转译器间仍比较 19 项。
- **负载校验**。所有轮次连预热都与固定输出校验值逐项核对。每种 ARM64 方案 19 × 10 × 4 × 3 = 2,280 次。出错版本保留差异并取消综合分，官转或原生基线校验失败则中止。校验通过只说明这些固定输出符合预期。
- **独立跑分**。CoreMark 1.0 单线程每秒迭代数取三次性能种子的中位数。2,000 字节堆内存，性能种子为 `0,0,0x66`，第三轮另测 `0x3415,0x3415,0x66`。ARM64 初始 400,000 次迭代，x86_64 为 640,000 次。短于 10 秒时加倍重跑，最多三次。按种子和迭代数核对各组件 CRC 与最终 CRC，核对计时、目标架构、编译参数及自检结果。跑分波动为最大值和最小值之差除以中位数。独立跑分不计入 19 项综合分。
- **指令正确率**。另有 768,000 组固定样本，结果位检查 16 字节，严格检查另含 4 字节 FPSR。独立 FMA 套件有 65,536 组，另计分母。软件参考是 QEMU AArch64 11.1.4 的两个 CPU 模型。主套件约 59.73% 为浮点边界或随机位输入。各轮重放同一输入，分母不乘三。若输出有波动，保留分轮记录并报告范围。详见 [指令测试说明](accuracy/README.md)。
- **适用范围**。衡量的是热循环 CPU 吞吐和指定样本的一致率。不能由此推算游戏帧率、启动速度、能耗、ARM 实机性能或实际应用出错概率。

## 文件与复核

| 输出 | 用途 |
| --- | --- |
| `report.html` | 独立可交互表格，支持切换负载、热力表、跨机导入与 CSV 导出 |
| `issue.md` / `comment.md` | 供人工审查的首帖和后续评论 |
| `summary.json` / `summary.csv` | 跨机交换文件和汇总表 |
| `workloads.csv` | 绝对毫秒、相对官转、配对原生、转译效率及每轮耗时 |
| `coremark.csv` / `coremark.txt` | 性能种子与验证种子的迭代数、时间、CRC 及中位数的完整编译参数 |
| `accuracy.csv` | 每轮的整数、常规浮点、边界浮点、主套件和 FMA 明细 |
| `instructions.csv` / `changes.csv` | 按指令形式统计的匹配数和末两版的逐样本变化。相同捕获合并列出轮次，有波动时不推断版本间的净变动 |
| `fpsr.csv` | 主套件中前 16 字节相同、仅 FPSR 不同的记录。按输入类型和指令列出实际值、参考值和数量。整数样本仅缺失第 27 位时，记为缺少 FPSR.QC 饱和标志 |
| `raw/` / `raw.sha256` | 计划、环境、组件校验值、冷启动记录、原始计时和压缩的逐指令输出，以及这些文件的 SHA-256 清单 |
| `Digitalis-v1-日期-时间-摘要.zip` | 默认生成的审查和归档包。保留报告与原始数据。逐字节相同的指令捕获只存一份，各轮文件可无损恢复。不会收入模拟器磁盘、私有日志、系统镜像和待测组件 |

`verify` 无需连接设备。传入 ZIP 时先按 `raw.sha256` 还原全部原始文件，再核对清单、重新计分并生成报告。直接传入结果目录时会在原目录更新报告，个人批注请另存。核对 Issue 记录时，把帖子中的清单摘要与复核后生成的 `comment.md` 末尾摘要对照。清单可发现意外变动，不能独立证明采集来源。离线自测命令为 `python -B -m unittest discover -s . -v`。发行 ZIP 内的 `KIT.sha256` 另列出测试包内所有源文件、二进制和参考的校验值，在 Linux 下可用 `sha256sum -c KIT.sha256` 核对。

正常退出会同步测试设备、关机并清理独立副本。指定 `--keep-lab` 或出现中断时可能留下 `.private-*`，里面有私有日志、设备映像和路径，**不要上传整个输出目录或该子目录**。排障时确认只处理独立根目录的实例，先通过该副本的管理器正常关闭，再清理对应临时目录。不要对日用实例、共享 ADB 或宿主进程批量操作。若切换版本后系统仍在运行已知旧库，脚本会忽略这次启动并重试一次，持续不符则拒绝记分。

## 来源与许可

测试脚本及项目既有测速工具沿用 [bench/ 的 AGPL-3.0-or-later](../LICENSE)。五项通用负载和独立 FMA 程序复用 [bench/workloads](../workloads)。其余 CPU 小程序和指令样本延续本项目的 Android ARM64 本地测试。第三方代码保留各自许可。参见 [构建与来源](provenance/README.md)、[CoreMark 许可](https://github.com/eembc/coremark/blob/96a71e474305e2ba177bcc5427a46f5429582bc8/LICENSE.md) 和复测包内的 `notices/`。
