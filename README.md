# ModAVDDigitalis

[English](README.en.md)

ModAVD 用的 [Digitalis](https://github.com/DigitalisX64) ARM64 转译层：让只有 arm64 版本的应用在 x86_64 的 Android 17 上运行。这里放构建流程、我们的补丁和钉住的上游版本，不复制上游源码。

## 仓库里有什么

| 文件 | 作用 |
|---|---|
| `upstream.json` | 钉住的上游打包工具和转译器提交 |
| `patches/` | 我们的补丁，按编号顺序打在转译器仓库上 |
| `SHA256SUMS` | 组件里 74 个文件的哈希，构建结果必须和它一致 |
| `VERSION`、`changelog.d/` | 组件版本和更新说明 |

现在带的补丁：

- `0001-lite-fp32.patch`：轻量翻译器的单精度融合乘加改走已有的软件实现，结果和 ARM 一致。
- `0002-vk-layer-enumeration.patch`：系统在应用载入 libvulkan 之前就枚举它自带的 Vulkan 插件时，按正确的参数调用，不再当成 NativeActivity 入口。
- `0003-lite-fp-estimate.patch`：`FRECPE` / `FRSQRTE`（倒数、平方根倒数估算）由翻译后的代码直接调用现有实现，不再逐条退回解释器；估算值改为查表，结果逐位不变。
- `0004-lite-flags-and-fma.patch`：轻量翻译器把条件标志留在 x86 标志寄存器里，用到时才写回；单精度融合乘加改用 FMA3，逐次检查结果，可能和 ARM 不同的情况再走软件实现。
- `0005-crypto-extensions.patch`：SHA-1、SHA-256 用 x86 的 SHA 指令，AES 的一轮合成一条 AES-NI 指令；CPU 不支持时走原来的路径。
- `0006-runtime-tiering.patch`：很短的热点代码也交给优化翻译器，编译期间继续跑旧代码；优化翻译器编译更快，进程启动时少填约 96 MB 的跳转表；修复寄存器分配的一处崩溃。
- `0007-memory-operands.patch`：LDP/STP 的偏移直接写进内存操作数；轻量翻译器的浮点和向量内存访问出错时，交给应用自己的信号处理。
- `0008-cheaper-barriers.patch`：STLR、DMB ISH、DMB NSH 用带锁指令代替 MFENCE，其他屏障不变。属性 `berberis.mfence_barriers=1` 可以退回 MFENCE。
- `0009-jni-thread-lookup.patch`：查当前线程和它的 JNIEnv 时不再做系统调用，也不再抢全局锁。
- `0010-heavy-integer.patch`：优化翻译器跨基本块转发寄存器，条件标志和进位直接用 x86 的，移位和位操作用 BMI 指令。
- `0011-heavy-fp.patch`：优化翻译器在循环里把标量浮点留在寄存器中，浮点比较直接接到跳转和选择上，除法、转换、估算不再绕路；修复无符号整数转单精度时的重复舍入。
- `0012-fork-while-translating.patch`：应用派生子进程时先等其他线程的翻译告一段落，子进程不会再卡在它们留下的锁上。
- `0013-atomic-faults.patch`：优化翻译器里的原子指令访问坏地址时，信号能到应用自己的处理函数。
- `0014-store-barriers.patch`：只管写的屏障和 STLR 补上 SFENCE，写到显卡驱动映射的内存时顺序也有保证。
- `0015-fp-environment.patch`：`FRINTX`、`FRINTI` 按应用设的舍入方式取整；优化翻译器不再漏掉浮点比较的“无效操作”标志。
- `0016-signal-state.patch`：信号处理函数看到的条件标志放在 ARM 规定的位置，改了也会生效；返回后恢复应用的浮点舍入方式；修复处理信号时的两处死锁。
- `0017-icache-clearing.patch`：`IC IVAU`（清指令缓存）由轻量翻译器直接翻译，只取消可能受影响的翻译，不再打断其他线程。
- `0018-peek-host-code.patch`：只查一个地址该跑哪段代码时，不再顺带给跳转表分配内存。
- `0019-signal-fp-state.patch`：信号处理函数改了 FPCR 或 FPSR，返回后会生效；被打断的是 x86 代码时，只改处理函数动过的部分。
- `0020-saturating-shift-qc.patch`：按寄存器移位的饱和指令（`SQSHL`、`UQRSHL` 等）补上饱和标志 FPSR.QC；优化翻译器支持这一族的向量移位，只有 64 位通道的饱和形式留在轻量翻译器。
- `0021-saturating-add-2d.patch`：两个 64 位通道的饱和加减（`SQADD`、`UQSUB` 等）不再退回解释器，64 位的饱和加减也会置 FPSR.QC。
- `0022-pairwise-min-max.patch`：轻量翻译器直接翻译向量的成对最大、最小值（`FMAXP`、`FMINP` 等），用到它们的循环因此能进优化翻译器；修正最大、最小值指令在清零模式下的结果和多置的“无效操作”标志。
- `0023-pair-address-mask.patch`：优化翻译器翻译 LDP/STP 时只去一次地址标签。
- `0024-multiply-without-accumulator.patch`：`MUL`、`SMULL`、`UMULL` 不再多加一次零。
- `0025-subp.patch`：`SUBP`、`SUBPS`（不带标签的地址相减）直接翻译，不再退回解释器。
- `0026-sha3-sha512.patch`：`EOR3`、`BCAX`、`RAX1`、`XAR` 和 `SHA512SU0`、`SHA512SU1` 直接翻译，不再退回解释器。
- `0027-constant-folding.patch`：轻量翻译器把连续几条算常数的指令合成一次赋值；优化翻译器遇到目标固定的间接跳转时，直接跳过去。

## 组件

Release 里的 `modavd-digitalis-<版本>.zip` 解开就是 ModAVD 整包里 `engine-next/digitalis/` 的内容。管理器在开机前按 `SHA256SUMS` 核对每个文件。

查看包里的 `MANIFEST.txt`，`modavd-version` 是仓库 `VERSION` 里的版本号，`modavd-patch-count` 是打包时的补丁数。测试包也有这两项，同版本的不同构建仍要比对 `SHA256SUMS`。

## 改补丁或换上游版本

1. 改 `patches/` 或 `upstream.json`，开 PR。
2. 检查会编出新的组件、跑完测试，在和 `SHA256SUMS` 对比那一步失败。这时附件 `modavd-digitalis-unpinned` 里已经有组件，可以先拿去上机测试。
3. 从同一次运行的 `built-SHA256SUMS` 附件取新清单，替换仓库里的那份，再推一次。构建结果要和新清单一致。测试和这一轮可以同时进行：测过的压缩包里的 `SHA256SUMS` 和仓库里的新清单相同，就是同一个组件。压缩包本身的哈希可能不同，因为里面写着编译日期。

ModAVD 管理器里也钉着 `SHA256SUMS` 的哈希，组件换了要一起改。通用的修复请同时提给上游，上游收了就从这里删掉。

## 发版

更新 `VERSION`，合并后在 main 的提交上推 `vX.Y.Z` tag。CI 重新编译、跑测试、核对哈希，再发布。

## 许可

构建文件和补丁按 [Apache License 2.0](LICENSE) 发布，组件的来源见 [NOTICE](NOTICE)。
