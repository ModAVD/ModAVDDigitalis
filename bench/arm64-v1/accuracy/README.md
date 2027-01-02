# ARM64 指令正确率

在每个转译器上分别运行同一对 ARM64 程序，输出与 QEMU AArch64 11.1.4 的软件参考逐条比较。程序、输入顺序和结果摘要固定。不同版本之间不混合正确率与性能分数。

| 套件 | 输入组数 | 内容 |
| --- | ---: | --- |
| suite · int | 194,560 | 190 段整数指令，各 1,024 组 |
| suite · typical | 114,688 | 112 段单、双精度浮点指令，各 1,024 组常规输入 |
| suite · special | 458,752 | 同 112 段各 256 组边界或随机位输入，采样 16 种 FPCR 模式 |
| fma | 65,536 | 独立的单精度融合乘加套件，16 种形式 × 16 种模式 × 256 组 |

主套件共 768,000 组，按上表前三行的顺序保存，FMA 另计。16 种模式覆盖四种舍入方向及 FZ 和 DN 开关。浮点边界与随机位占主套件的 59.73%。统计口径只适用于这些样本。参考没有使用 ARM 真机，不能由此推断游戏出错率。

- 每条记录为 20 字节。前 16 字节是结果位，标量整数项中也包含 NZCV。最后 4 字节为浮点状态寄存器 FPSR。
- `value` 统计前 16 字节逐位相同的记录数，保留 NaN 的编码和正负零差异。`exact` 要求全部 20 字节相同。每项除以各自 `total` 即为一致率。一条向量不论几个通道产生差异都只算一次。
- `sha256`、`reference_sha256` 和 `program_sha256` 分别对应解压后的捕获、软件参考和 Android 可执行文件。`exit_code` 为运行时退出码。FMA 程序发现粘滞标志丢失或非活动通道非零时返回 1，只有字节数完整且文件校验通过时才继续统计。

## 单次采集

在已启动的专用 Android 17 Google Play x86_64 实例上执行。使用该测试根目录的私有 ADB 端口，禁止默认端口 5037。把 `EXPECTED` 设为期望载入的转译库 SHA-256。首次运行使用新的报告名。

```sh
python3 -B accuracy/check.py --adb "$ADB" -P "$PORT" -s "$SERIAL" \
    --bridge-sha256 "$EXPECTED" --out "$OUT/check.json"
python3 -B accuracy/check.py --verify "$OUT/check.json"
```

`--out` 旁边生成 `check.suite.bin.xz` 与 `check.fma.bin.xz`。可指定多个 JSON 给 `--verify`，在本机解压、重新核对摘要与逐组计数。复核仅需 Python 3 标准库，无需启动实例。离线自测可运行 `python3 -B accuracy/test_check.py`。

## 重建程序与验证参考

预编译的 Android 程序位于 `bin/`。重建需要按 [ModAVDDigitalis v1.2.5 的编译说明](https://github.com/ModAVD/ModAVDDigitalis/tree/v1.2.5/bench) 准备含 ARM64 Bionic libc.so 的 AOSP 工作树和 Clang r584948b，另备 qemu-aarch64-static 11.1.4 与 xz。路径可由参数或环境变量指定。

```sh
QEMU_AARCH64=qemu-aarch64-static bash accuracy/build.sh "$AOSP"
```

构建脚本基于 `data/plan.json`、`tools/inputs.py` 与 `tools/restore.py` 重建主套件。它还会重编 [fma-check.c](../../workloads/fma-check.c)。Android 和 Linux 版本的哈希均须匹配 `data/pins.json`，主套件的两份 .text 也须相同。Linux 静态程序分别在 Cortex-A53 与 Cortex-A76 两种 QEMU 模型上重放。两次输出须逐字节相同且与固定摘要一致。已有的 `data/*-qemu.bin.xz` 会逐字节核对，没有时按通过校验的输出生成。

输入顺序及种子沿用 2026 年 12 月 29 日的本地 ARM64 准确率测试。FMA 程序来自 [ModAVDDigitalis v1.2.5](https://github.com/ModAVD/ModAVDDigitalis/blob/v1.2.5/bench/workloads/fma-check.c)，作者 [3265204](https://github.com/3265204)，按 [AGPL-3.0-or-later](../../LICENSE) 发布。
