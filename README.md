# ModAVDDigitalis

[English](README.en.md)

ModAVD 用的 [Digitalis](https://github.com/DigitalisX64) ARM64 转译层：让只有 arm64 版本的应用在 x86_64 的 Android 17 上运行。这里保存改过的两个完整源码树、构建流程及上游版本。

ModAVD 的 Windows 整包自带这个组件，新引擎的 Google Play 实例默认用它。

## 仓库里有什么

| 文件 | 作用 |
|---|---|
| `upstream.json` | 钉住的上游打包工具和转译器提交 |
| `src/binary_translation/`、`src/native_bridge_support/` | 改过的完整源码树；迁移前的改动见[历史清单](docs/changes.md) |
| `component-files.txt` | 组件 `system/` 目录下该有的文件，构建结果多一个、少一个都不行 |
| `changelog.d/` | 更新说明 |
| [`bench/`](bench/README.md) | 测转译速度、核对浮点结果的工具，不进组件 |

## 改源码和更新上游

直接改 `src/` 里对应项目的文件，不再写补丁或排编号。

更新转译器时，在上游检出里取齐新旧提交，用 `git diff --binary --full-index <旧提交> <新提交> > upstream.diff` 导出差异。回到本仓库根目录，取到上游对象，再套差异：

```sh
git fetch <上游检出> <新提交>
git apply --3way --directory=src/binary_translation upstream.diff
```

解冲突，核对结果，更新 `upstream.json` 的转译器提交。更新 native bridge support 时换成它的目录，并把 `NATIVE_BRIDGE_PIN` 对齐打包工具的 Android 17 钉子。开 PR，每个新头的整套 CI 都要维护者批准。每个文件的哈希由 CI 生成，写在组件自带的 `SHA256SUMS` 里，不提交到仓库。只搬源码、不该改变成品时，拿改动前后两次运行的 `built-SHA256SUMS` 比一比，应当一样。

## 发版

CI 自动发版（[auto-release.yml](.github/workflows/auto-release.yml)）。main 的检查跑完后看一次，之后每小时再看一次，下面几条都满足就发：

- 合并队列是空的，main 最新提交的检查全部通过。
- 编出的组件和上一版不一样。只改测试、CI、文档不会发版。
- CI 的[速度检查](bench/README.md#ci-里的速度检查)里，没有一项比上一版慢过 5%。

版本号从上一个 tag 往后推：`changelog.d/` 里有新增（`feat`）或移除（`remove`）进第二位，其他进第三位。然后建 tag，重新编译、跑测试、核对哈希，再发布。tag 建好就不能改也不能删。

不发的原因写在那次运行的摘要里。检查没过或慢过 5% 时，运行会失败；修好合入后会自动再判断。要暂停自动发版，在 Actions 页停用 Auto release。维护者也可以自己在 main 的提交上推 `vX.Y.Z` tag 来发。

## 组件

Release 里的 `modavd-digitalis-<版本>.zip` 解开就是 ModAVD 整包里 `sdk\emulator\engine-next\digitalis\` 的内容。管理器开机时按 `SHA256SUMS` 核对每个文件，再用整包清单确认这份 `SHA256SUMS` 是随包的。组件换版本不用改管理器。

要用自己编的组件：

1. 关掉实例，用压缩包里的内容替换 `sdk\emulator\engine-next\digitalis\`。
2. 在实例设置的「ARM64 转译层」里选 Digitalis，或运行 `modavd set <编号> --next-translator digitalis`。留在自动时，管理器只用随包的版本，对不上就改用 Google 的转译层。
3. 冷启动。实例里已有旧版时，第一次冷启动沿用旧版，再冷启动一次换成新的。

压缩包里 `MANIFEST.txt` 的 `modavd-version` 是发布的版本号，不是发版时编的组件写 `0.0.0`。同版本的不同构建用 `SHA256SUMS` 区分。

## 排障日志

排查应用启动卡住或指令翻译失败时，可以在使用 Digitalis 的实例里临时打开详细日志。在有权设置系统属性的 Android shell 里运行 `getprop | grep -F 'berberis.flags]'`，记下 `berberis.flags` 的原值。只有列表里没有这一项时，才沿用 `ro.berberis.flags` 的值。

在原有的逗号分隔列表末尾加上 `runtime-diagnostics`，用 `setprop berberis.flags` 写回完整列表。例如，原来只有 `accurate-sigsegv` 时，运行 `setprop berberis.flags accurate-sigsegv,runtime-diagnostics`。原来没有开关时，运行 `setprop berberis.flags runtime-diagnostics`。

彻底退出并重新启动应用，复现问题后收集 logcat。查找 `JIT break`（前 20 次，之后每 5 万次记录一次）、`DlOpen ENTER` 和 `DlOpen EXIT`（客体库加载起止）、`interp #`（前 25 次进入解释器时采样）。

排查完把 `berberis.flags` 恢复为原值，再重启应用。原来没有这个属性时，冷启动实例即可清除临时设置。

## 参与

问题开在 [ModAVD 的 Issues](https://github.com/ModAVD/ModAVD/issues)。PR 怎么提、怎么审见[参与开发](https://modavd.github.io/develop/)，修错和优化性能的规矩（功能第一，修复最多慢 5%）、给 AI 工具看的说明在 [AGENTS.md](AGENTS.md)。

## 许可

源码树保留各自的上游许可声明。构建文件按 [Apache License 2.0](LICENSE) 发布，`bench/` 按 [AGPL-3.0-or-later](bench/LICENSE) 发布。组件的来源见 [NOTICE](NOTICE)。

### ARM64 指令对照

PR 的 Checks 在原有构建中一并编出 Linux 测试运行器；它不是组件内容。整数指令按六个类别生成批量静态 ELF，在 ARM 主机和 QEMU 上取得独立答案，在三个 Digitalis 模式逐位核对。完整状态、未测清单、热编译证明和复现命令见 [测试说明](tests/insn/README.md)。不要用测试产物替换发布组件。访存各组还核对有效地址、前后哨兵、基址写回、独占监视器、原子操作和标签相关的寄存器值；真正带标签映射的 mte 场景仍待测，场景表区分硬件不可用和实测通过。固定输入按原登记精确核对；手动换种子时追加的随机输入，若同一用例、同一执行档曾登记过相同字段类，只记录具体数值差异，不单独判红（内存和前后哨兵为同一类），新字段错误仍判红。
向量用例按通道放入不同边界值，核对完整 V 寄存器和 FPSR。浮点向量额外加入至少 32 个默认 FPCR 固定输入、旧输入不变，默认设置下的随机错值和标量用同一判据。见[向量对照说明](tests/insn/vector.md)。

### ARM64 程序对照测试

Checks 的 programs 作业将同一个 ARM64 静态 ELF 在 ARM 真机和 Digitalis 三种模式运行，逐项核对系统调用的返回值、errno 和结构数据。测试脚本和本地 Linux 复现步骤见 [tests/programs/README.md](tests/programs/README.md)。新增用例须增加观测值与独立期望，并只在三种模式均有值证据时缩减待测清单；未测不算通过。

第 2 批采用命名用例与类别×模式分片（同一套 ARM 原生参考，最多并行 3 个 B 作业）。新增用例在 `expectations.json` 声明覆盖子项、独立退出状态/信号、范围/关系/允许值集合；线程号与轮次随每条原始观测即时写出。详见 [命名用例与分片说明](tests/programs/README.md#named-cases-categories-and-real-processthread-observations-batch-2)。在 Linux 上可按文档给运行和比较命令加 `--category`，缺片会被覆盖守卫拒绝。

第 3 批收紧了 BASE heavy 证据和已合观测例外名单、单个非 0 CPU 的 getcpu、确定真正排队等待并被唤醒的 futex，以及普通进程信号的真实字段/寄存器/PC/嵌套/中断读操作验收。详见 [第 3 批测试说明](tests/programs/README.md#batch-3-tighter-observations-actual-signals-and-futex-wake)；仍由 GitHub CI 三模式核值，不代表全部信号和寄存器子项已清空。

## 安卓转译测试

PR 的 Checks 在一次性 Android 17 x86_64 模拟器上，用同一轮组件核对静态 ARM64 程序的数值、系统默认转译的实际映射和文件哈希、ARM64 APK 启动及 JNI 参数和返回值。六个分片都做健康核对，包含系统重启历史、宿主特性和客体扩展；仅测试中的场景通过，不代表游戏兼容性或全部库转发已验收。运行方法和新增用例见 [Android tests](tests/android/README.md)。

指令对照现有加密指令与用户态系统寄存器分片，PR 自动比较 ARM、QEMU 和 Digitalis 的实际结果。类别和重跑方法见[指令测试说明](tests/insn/README.md#crypto-and-el0-state)。

**标量浮点测试。** PR 的 ARM reference、QEMU reference 和三个 Digitalis 模式逐输入核值；执行路径以测试 runner 真实收据为准。类别、单条复跑、边界数据和新增用例的入口见[指令测试指南](tests/insn/README.md)及 `tests/insn/fp.py`。
