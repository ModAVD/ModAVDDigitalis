# 组件和测试程序的来源

计时程序、校验参考和发布包按 SHA-256 锁定。重跑测试无需编译。下面的步骤供检查输入和重新构建使用。

## 两份未改动的上游对照

- `--upstream` 读取 [上游提供的 Android 17 预编译包](https://github.com/DigitalisX64/digitalis_prebuilts/releases/tag/android17-2026-11-23-5d66dd11)。转译器提交开头为 `5d66dd11`。用它可以比较公开发布的上游版本。
- `--pinned` 使用与本次九个 ModAVD 版本同源的 [转译器 29380704](https://github.com/DigitalisX64/platform_frameworks_libs_binary_translation/tree/293807044be2ea9d714d6dd3a14dde50cddaf584)。构建时未应用 ModAVD 对转译器和 `native_bridge_support` 的任何补丁。上游支持库提交为 `3d6ed1bcc2f0be54f92cf40458253647e8891176`，[打包工具](https://github.com/DigitalisX64/digitalis_prebuilts/tree/631dc9b3fae1a55bff2aa9f67bc546a09c3365fc)提交为 `631dc9b3`。比较同源构建更适合估计整组补丁的影响，无法单独归因给其中一个补丁。

[SOURCES.json](SOURCES.json) 保存本次同源构建使用的完整版本清单。实际构建复用已取回的 AOSP 源文件和系统库，使用空的构建输出目录。另起一棵相同的干净源码树，套用 [v1.2.5 发布提交](https://github.com/ModAVD/ModAVDDigitalis/tree/18f25e80088a0b9392a8dfb7cd95da4a1089bf8e) 的两组补丁重新构建，74 个系统文件与正式版逐个一致。压缩包内的日期和构建用户名可以不同。核对对象为 `system/` 的每个文件及 `SHA256SUMS` 本身。

| 文件清单 | 文件数 | 清单 SHA-256 |
| --- | ---: | --- |
| [上游同源原版](upstream.sha256) | 74 | `bbb82392766bdfdd9e1dd62ac54f8d991b04155815384e5d92af769e8bbfbc1e` |
| [同源加补丁重建](rebuilt-v1.2.5.sha256) | 74 | `b083b46670c7671253fb2b1b54881977a534f69ab054910e2eb5e8171e91c8bf` |
| [v1.2.5 发布清单](https://github.com/ModAVD/ModAVDDigitalis/blob/v1.2.5/SHA256SUMS) | 74 | `b083b46670c7671253fb2b1b54881977a534f69ab054910e2eb5e8171e91c8bf` |

本次上游同源压缩包名为 `digitalis-prebuilts-android17-2026-12-30-29380704.tar.gz`，SHA-256 为 `fa5cbf0431be64f785cca5323067ba7c2e1019e56b4c40c328b51842e7f7950e`。

## 在 Linux x86_64 重新构建

在测试脚本根目录执行。需要 Bash、Git、Python 3、适用于 AOSP 的工具链依赖、binutils、e2fsprogs、erofs-utils 和 jq。新目录应不含空格，准备足够的网络流量与磁盘空间。编译流程依据 [项目构建步骤](https://github.com/ModAVD/ModAVDDigitalis/blob/v1.2.5/.github/actions/build-component/action.yml) 编写。重建脚本会从上游重新取源码与系统库，只需要生成未修改版时只运行第一条。

```sh
bash provenance/build-upstream.sh "$PWD/plain"
git clone --depth 1 -b v1.2.5 https://github.com/ModAVD/ModAVDDigitalis release
bash provenance/build-upstream.sh "$PWD/control" "$PWD/release"
```

仅 `plain/dist/` 里的 tar.gz 用于 `--pinned`。重建控制组用于核对来源，运行测试时依旧采用 GitHub 的原始正式版 ZIP。自行调整编译器、文件或补丁得到的组件请用 `--new`。

## 重建 Android 测试程序

CPU 测试在同一棵构建后的 Android 17 源码树中生成 ARM64 和 x86_64 可执行文件。编译器为 Android Clang 22.0.1 r584948b。Android 37 目标、链接参数、浮点合并策略和指令集选择见 [cpu/build.sh](../cpu/build.sh)。独立计时的五个链表与状态机子项只用于 19 项综合分。另有未修改的 EEMBC CoreMark 1.0 用于每秒迭代数，按其原始清单校验源码，单线程、堆分配。输入种子、CRC、迭代和时间见每份报告的 `raw/`、`coremark.csv` 和 `coremark.txt`。

```sh
git clone https://github.com/eembc/coremark coremark
git -C coremark checkout --detach 96a71e474305e2ba177bcc5427a46f5429582bc8
bash cpu/build.sh "$PWD/plain/aosp" "$PWD/coremark" "$PWD/cpu/bin"
QEMU_AARCH64=qemu-aarch64-static bash accuracy/build.sh "$PWD/plain/aosp"
```

在没有 `cpu/bin` 的干净检出目录运行上述命令。CPU 构建脚本为 12 个程序核对 [固定哈希](../cpu/data/binaries.sha256)。指令程序按 [正确率说明](../accuracy/README.md) 重建，两种 QEMU CPU 模型须逐字节一致且通过固定摘要校验。主套件汇编直接设置 FPCR、清除 FPSR，逐条记录结果。FMA 独立程序用 `-O2`，不计入耗时。核对指令输出没有使用实际 ARM 硬件。

可选的独立校验命令为 `bash cpu/check-coremark.sh "$PWD/coremark"`。该脚本在 Linux x86_64 上用 GCC 编译未修改的 CoreMark，核验两种种子及所有允许迭代数下的组件 CRC 和最终 CRC。只使用校验码，不把宿主执行时间混入 Android 跑分。短于 10 秒的 Android 计时一律舍弃并增加迭代数。
