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
- `0003-neon-fp32-estimate-jit.patch`：将 ARM64 NEON FP32 向量倒数与平方根倒数估算留在 JIT 转译区内执行，共用现有解释器的整数估算算法、结果和累计异常标志，不使用 x86 近似指令。FP16、FP64 及标量 JIT 路径保持原状；现有解释器未实现的 FZ 和定向溢出舍入不在此补丁范围内。

## 组件

Release 里的 `modavd-digitalis-<版本>.zip` 解开就是 ModAVD 整包里 `engine-next/digitalis/` 的内容。管理器在开机前按 `SHA256SUMS` 核对每个文件。

## 改补丁或换上游版本

1. 改 `patches/` 或 `upstream.json`，开 PR。
2. 检查会编出新的组件，在和 `SHA256SUMS` 对比那一步失败。从这次运行的 `built-SHA256SUMS` 附件取新清单，替换仓库里的那份。
3. 再推一次，构建结果要和新清单一致。

ModAVD 管理器里也钉着 `SHA256SUMS` 的哈希，组件换了要一起改。通用的修复请同时提给上游，上游收了就从这里删掉。

## 发版

更新 `VERSION`，合并后在 main 的提交上推 `vX.Y.Z` tag。CI 重新编译、跑测试、核对哈希，再发布。

## 许可

构建文件和补丁按 [Apache License 2.0](LICENSE) 发布，组件的来源见 [NOTICE](NOTICE)。
