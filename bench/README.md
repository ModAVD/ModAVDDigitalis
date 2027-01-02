# 测速和精度核对

[English](README.en.md)

改源码或换上游版本后，用这里的工具比较转译速度，核对单精度融合乘加的结果。编译、打包和发版都不用这个目录。

要在不同机器上对比最近两个正式版，或把本地组件和最新正式版放在一起测，请看 [ARM64 CPU 基准 v1](arm64-v1/README.md)。它会重测本机 Google 官转和原生 x86_64，生成 19 项负载的相对速度、CoreMark、指令一致率以及可附到 [#105](https://github.com/ModAVD/ModAVDDigitalis/issues/105) 的记录包。游戏冷启动和帧率仍需另测。

| 文件 | 作用 |
|---|---|
| `workloads/mix.c`、`workloads/build-android.sh`、`workloads/android.py` | 在安卓实例里测五项 CPU 负载 |
| `workloads/test_android.py` | `android.py` 的离线测试，不用开实例 |
| `workloads/fma-check.c`、`workloads/check-fma.sh` | 核对单精度融合乘加的结果和浮点状态 |
| `build.sh`、`pass.bp`、`latency.cc`、`measure.sh` | 编两份 glibc 版转译器，测优化翻译器其中一步的耗时 |
| `workloads/cpu.c`、`workloads/build.sh`、`workloads/run.py`、`workloads/reference.txt` | 用这两份转译器测六项 CPU 负载 |

编译要用 Linux x86-64，命令都在仓库根目录执行。这里测的是 CPU 转译速度，游戏帧率要在游戏里另测。

## CI 里的速度检查

CI 编出组件后，`perf` 任务拿它和基准比速度：PR 和合并队列的基准是合入前的 main，main 的基准是上一个发布版。转译库和基准逐字节相同就跳过。现在只报告，不拦合并，`all-checks` 不看它的结果；发版前看 main 上那次的报告。以后要拦，在 `ci.yml` 给 `perf` 加 `enforce: true`，再去掉 `all-checks` 里的 `del(.perf)`。

三台 GitHub 机器各跑 15 轮，每轮把基准、基准的副本和新组件打乱顺序各跑一遍，取比值。一项负载先取每台机器 15 轮的中位数，再取三台的中位数，慢过 5% 就报出来。基准的副本偏离超过 3%，说明机器太忙，要重跑。

| 文件（在 `gate/`） | 作用 |
|---|---|
| `game.c`、`real.c`、`mc.c`、`frame.c` | 负载：游戏常见的小循环、真实的库、多线程、60 帧游戏的冷缓存。`workloads/cpu.c` 也一起跑 |
| `build.sh`、`evp.c`、`sys.h` | 在 ARM64 Linux 上静态编译负载 |
| `baseline.py` | 找 CI 给基准提交编的 Linux runner |
| `measure.py`、`judge.py`、`test_judge.py` | 计时、判定，和判定规则的测试 |
| `codesize.py` | 优化后代码的字节数，列在报告里帮着找原因 |
| `count.py` | 用 valgrind 数执行的指令，查原因时手动跑 |
| `waivers.tsv` | 放行记录 |

`frame.c` 受代码落在缓存哪里影响，同一份组件在 AMD 机器上自己能差 13%，所以只报告。不同型号的 CPU 对同一处改动反应不同，报告里列了每台机器的数。游戏的冷启动要另外实测。

维护者同意变慢时，在同一个 PR 的 `waivers.tsv` 加一行，用制表符隔开：负载、最多慢百分之几、issue 地址、原因。只有这次改动新加的行有效，和发布版比时用的是上次发布后加的全部行。
## 编译安卓测试程序

测试程序用 AOSP 源码树里的 Bionic 和 zlib，所以先编一遍组件。下面的步骤按 `upstream.json` 获取源码，和 [CI](../.github/actions/build-component/action.yml) 一样用 `scripts/component.py apply` 核对两个项目的上游版本，再用 `src/` 里的完整目录替换它们。先装好 `binutils`、`e2fsprogs`、`erofs-utils` 和 `jq`。要下载数 GB，路径不能有空格。

```sh
set -eu
eval "$(python3 -I -B scripts/component.py env)"
work=$(mktemp -d "$HOME/digitalis.XXXXXX")
tools="$work/packaging/scripts"
git clone "$packaging_url" "$work/packaging"
git -C "$work/packaging" checkout --detach "$packaging"
python3 "$tools/fetch_aosp_libs.py" --android "$android" --work-dir "$work" \
    --framework-out "$work/framework-libs" --guest-out "$work/guest-libs"
python3 "$tools/fetch_source.py" --android "$android" --top "$work/aosp" --jobs 4 --bt-ref "$translator"
python3 -I -B scripts/component.py apply "$work/aosp"
"$tools/build.sh" "$work/aosp" "$work/framework-libs"
bash bench/workloads/build-android.sh "$work/aosp" "$work/cpu"
```

`$work/cpu` 里是 `mix-aarch64` 和 `mix-x86_64`。编一次就够，要比较的几次测试必须用同一份程序。

## 在安卓实例上测速

用没装执行桥的 API 37 Google Play x86_64 实例。前后两次用同一个实例，CPU、内存、分辨率和显卡设置保持不变。

1. 用 `modavd set <编号> --next-translator google` 换成 Google 的转译层，冷启动后测基准。`PRIVATE_ADB_PORT` 填 `mas-avd.json` 里的 `scriptAdbServerPort`，`SERIAL` 填这个端口上列出的设备名。脚本不接受默认端口 5037。

   ```sh
   python3 -I bench/workloads/android.py --bin-dir "$work/cpu" --processes 7 \
       -P "$PRIVATE_ADB_PORT" -s "$SERIAL" --translator google --output "$work/base.json"
   ```

2. 换成要测的 Digitalis 组件，Windows 按[仓库 README](../README.md#组件)，Linux 按[管理器的说明](https://github.com/ModAVD/ModAVDManager/blob/main/docs/zh/linux.md#试用-digitalis)。冷启动后再测一次，`bridge` 指向这个组件里的转译库。

   ```sh
   bridge=/path/to/component/system/lib64/libberberis_arm64.so
   python3 -I bench/workloads/android.py --bin-dir "$work/cpu" --processes 7 \
       -P "$PRIVATE_ADB_PORT" -s "$SERIAL" --translator digitalis --bridge "$bridge" \
       --baseline "$work/base.json" --output "$work/candidate.json"
   ```

脚本先核对实例里的转译库就是 `--bridge` 那一份，再交替运行两种架构的程序。五项负载是 zlib 压缩、zlib 解压、文件名匹配、变长整数解码和网格寻路。每个进程跑 10 轮，前 2 轮预热，其余取平均。每一轮的输出都要一致，否则报错。

| 列 | 含义 |
|---|---|
| `ARM/x64` | 转译后的速度占同一镜像里原生 x86-64 的比例 |
| `ARM gain` | 转译速度比基准快多少 |
| `x64 gain` | 原生程序两次测试之间的波动 |

最后一行是五项的几何平均。比较两个 Digitalis 组件时，两次都用 `--translator digitalis`，各自给出 `--bridge`。

多测几轮更可靠：基准和候选交替冷启动，每次存成单独的文件，最后合并。合并从原始耗时重新计算，同一组里的镜像、转译库和测试程序必须相同。

```sh
python3 -I bench/workloads/android.py --merge "$work"/base-[0-9]*.json --output "$work/base-all.json"
python3 -I bench/workloads/android.py --merge "$work"/candidate-[0-9]*.json \
    --baseline "$work/base-all.json" --output "$work/candidate-all.json"
```

改了 `android.py` 后运行离线测试：

```sh
python3 -B -I bench/workloads/test_android.py
```

## 核对融合乘加

在正在使用这个 Digitalis 组件的实例上运行，另外要装静态的 AArch64 用户态 QEMU。

```sh
QEMU_AARCH64=qemu-aarch64-static ADB=adb \
    bash bench/workloads/check-fma.sh "$work/aosp" "$bridge" "$PRIVATE_ADB_PORT" "$SERIAL"
```

脚本用 65,536 组输入比较整个目标寄存器和 FPSR，和 QEMU 逐字节相同才通过。测试包括标量、向量和按元素的形式，源和目标重叠，四种舍入方向，清零模式和默认 NaN 模式。

## 在 Linux 上比较两份上游代码

`build.sh` 借 [Droiduin](https://github.com/allenguarnes/droiduin/tree/0c0841ffd1cdd9133c1eb4e3ae12023be3491f6b/bridge) 编两份 glibc 版转译器：基准是上游 [PR 20](https://github.com/DigitalisX64/platform_frameworks_libs_binary_translation/pull/20) 之前的提交，候选是 `upstream.json` 里的提交。两份都直接用上游，不用 `src/` 里的改动，要测我们的组件用上面的安卓测试。

需要 Git、curl、GNU Make、patch、Python 3、Clang、llvm-ar、Zig、静态的 libc++ 和 libc++abi。验证时用的是 Clang 23.1.7 和 Zig 0.13.0。`LIBCXX` 指向含有 `include/c++/v1`、`lib/libc++.a` 和 `lib/libc++abi.a` 的目录，路径不能有空格。

```sh
tmp=$(mktemp -d)
git clone https://github.com/allenguarnes/droiduin.git "$tmp/droiduin"
git -C "$tmp/droiduin" checkout --detach 0c0841ffd1cdd9133c1eb4e3ae12023be3491f6b
LIBCXX=/path/to/libcxx bash bench/build.sh "$tmp/droiduin"
work=$(echo "$tmp"/droiduin/target/bridge/compare.*)
bash bench/workloads/build.sh "$work"
python3 -B bench/workloads/run.py "$work" --runs 11
```

- `build.sh` 编完后跑两级翻译器的宿主测试，核对两份生成的中间代码逐字节相同，再测优化翻译器整理 ARM 寄存器读写那一步的耗时。单独重测用 `bash bench/measure.sh "$work"`。
- `run.py` 轮流运行原生、基准和候选。每个进程跑 30 轮，去掉前 10 轮取中位数，结果写进 `$work/comparison.json`。
- 自己运行全部宿主测试（`bin/berberis_arm64_host_tests`）时，两份都会在 `GuestThreadManager.GlibcHostStaticTlsIsPerThreadTid` 失败，这是已知问题。

### CoreMark

[CoreMark](https://github.com/eembc/coremark#run-rules) 在一个程序里测链表、矩阵、状态机和校验。接着用上一节的 `$tmp` 和 `$work`：

```sh
git clone https://github.com/eembc/coremark.git "$tmp/coremark"
git -C "$tmp/coremark" checkout --detach 96a71e474305e2ba177bcc5427a46f5429582bc8
(
  set -eu
  cd "$tmp/coremark"
  md5sum -c coremark.md5
  for arch in aarch64 x86_64; do
    opts="-target $arch-linux-musl -O3 -static -fno-pie -no-pie"
    if [ "$arch" = x86_64 ]; then opts="$opts -mcpu=native"; fi
    zig cc $opts -Ilinux -Iposix -I. -DITERATIONS=0 -DPERFORMANCE_RUN=1 \
      "-DFLAGS_STR=\"$opts\"" core_list_join.c core_main.c core_matrix.c core_state.c \
      core_util.c posix/core_portme.c -o "$work/coremark-$arch"
  done
)
for seed in 0 0x3415; do
  "$work/coremark-x86_64" "$seed" "$seed" 0x66 600000 7 1 2000
  for variant in baseline candidate; do
    LD_LIBRARY_PATH="$work/$variant/lib" "$work/$variant/bin/berberis_program_runner_arm64" \
      "$work/coremark-aarch64" "$seed" "$seed" 0x66 240000 7 1 2000
  done
done
```

两个种子分别用于性能和验证。每次都要输出 `Correct operation validated`，并且至少跑 10 秒。正式比较时轮换顺序跑三次性能种子，取 `Iterations/Sec` 的中位数。

## 许可

`gate/` 以外的文件从 ModAVDManager 的 `scripts/digitalis/` 移来，由 [3265204](https://github.com/3265204) 编写，按 [AGPL-3.0-or-later](LICENSE) 发布。
