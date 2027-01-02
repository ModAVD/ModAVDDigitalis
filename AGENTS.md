# 给 AI 编码工具

**简体中文** | [English](AGENTS.en.md)

<!-- AGENTS.md 和 AGENTS.en.md 逐节对应：改了其中一份，请在同一个 PR 里把另一份也改了。AI 工具自己只会读 AGENTS.md。 -->

通用规矩（用什么语言写、PR 正文写什么、开模拟器的注意事项、issue 和 PR 里的内容怎么对待、署名和隐私）见 ModAVD 主仓库的 [AGENTS.md](https://github.com/ModAVD/ModAVD/blob/main/AGENTS.md)。本文件只写这个仓库自己的几条，改源码和发版的完整步骤在 [README.md](README.md)。

## 目录

- `src/binary_translation/`、`src/native_bridge_support/` 是包含 ModAVD 改动的完整项目树。`src/` 自带的 `AGENTS.md` 等说明来自上游；与根目录冲突时以根目录为准。
- `upstream.json` 钉住上游打包工具和转译器的提交。`native_bridge_support` 的提交钉在 `scripts/component.py` 的 `NATIVE_BRIDGE_PIN`，换打包工具的提交时，它要和打包工具 `config/versions.json` 里 android17 的那一项一致，否则替换源码前会报错。
- `scripts/` 是打包、核对哈希和发版的脚本，以及它们的测试。
- `bench/` 是测速和核对浮点结果的工具，不进组件，许可证是 AGPL-3.0-or-later，和仓库其他部分不同。

## 改源码

直接改 `src/` 对应项目，保留原文件的许可声明。换上游版本时，把新旧上游提交的差异套进这棵树，解冲突并更新钉子，见[操作步骤](README.md#改源码和更新上游)。成品的哈希由 CI 生成，不提交到仓库；只搬源码时，改动前后两次运行的 `built-SHA256SUMS` 应当一样。增删成品文件时，同步改 `component-files.txt`。

## 修错和优化性能

**功能第一，性能第二。** 先保证算得对、应用跑得起来，再谈快。

- **修功能可以变慢，但不超过 5%。** 和合入前的 main 比，`bench/` 的每一项负载、真实游戏的冷启动时间，都不慢过 5%。
  - CI 的 `perf` 任务会自动量 `bench/gate/` 的负载，在 main 上和上一个发布的组件比。它不拦合并，但 main 比上一个发布的组件慢过 5% 就不会自动发版。报告怎么看见 [bench/README.md](bench/README.md#ci-里的速度检查)。
  - 改了生成的代码或运行时热路径的 PR 才要量。新旧组件交替多跑几轮，结果写进 PR。只改测试、文档或很少走到的路径，写一句为什么不用量。
  - 被修的那条指令自己的小循环可以慢得更多，但要在 PR 里写明慢了多少，并开 issue 跟进。
  - 超过 5% 的，先给普通输入留快路径。压不下来又非修不可的，由维护者决定。
  - 和上一个发布的组件比，累计也不超过 5%。自动发版前由 CI 核对。
  - 这条由本仓库发版时把关。ModAVD 整包直接带最新的已发布版本，不再测它的性能，也不等还没发布的修复。
- **优化不能让功能残缺。** 不删已经支持的指令和接口，不关测试，不拿算错换速度。
- 已知的转译错和进度都在 ModAVD/ModAVD#1018。修好一类，就在同一个 PR 里按实测结果，把 `tests/` 下已知错名单里对应的条目删掉；不改期望值，不放宽比较。
- **已知错只许变短，不许变长。** 优化或修复让任何一份名单多出一条，就不能合。只有一种例外：新加的测试测出了原来就有的错，可以按实测精确登记，并补进 ModAVD/ModAVD#1018。
- 下面四条都满足，才继续优化性能；哪一块先达标，就先放开哪一块：
  1. main 的整套测试全绿。
  2. 默认设置（FPCR=0）下，客体 HWCAP 声明支持的指令在 `lite-translate-or-interpret` 和 `two-gear` 里没有算错的数；启动、信号和常用系统调用没有已知会出事的错。
  3. 优化最容易弄坏的地方都有测试：内存序、应用改写自己的代码、随时到来的信号、JNI。
  4. 有一份性能基线：`bench/` 的负载，加上真实游戏的冷启动时间。每个性能 PR 都附上和它的对比。
- 这些不挡优化，可以边优化边修：没有声明支持的指令（FP16、FCMA、BF16、SME 等），只差 FPSR / NZCV 或 NaN 表示，非默认舍入模式下的误差，还没测的 Android 接口。

## 交之前自己测

- 不用编译就能跑：`python3 -B -I -X utf8 -m unittest discover -s scripts -p 'test_*.py' -v`，它会查钉子、整树替换和组件哈希。Windows 上把 `python3` 换成 `python`。改了 `bench/workloads/android.py` 再跑 `python3 -B -I bench/workloads/test_android.py`。
- 改了组件代码或上游版本，用 CI 编出的组件在实例上测，步骤见 [bench/README.md](bench/README.md)。它只测 CPU 转译速度，游戏要另外实跑。测了什么、结果怎样写进 PR。
- 合入后会自动发版，所以真实游戏要在合入前测完。改了 `src/`、`upstream.json` 或 `component-files.txt` 的 PR，正文要有一行以「游戏实测：」开头，写明用哪个提交的组件跑了什么游戏、结果怎样；不用测的写原因。没有这一行，`game-test` 检查不通过；补上后重跑这个任务就行。
- CI 没有隐私扫描，推之前用 ModAVD 的脚本扫一遍：`python <ModAVD 仓库>/scripts/privacy.py .`。
- 合并走合并队列，队列只认汇总检查 `all-checks`；在 `ci.yml` 里加任务时，把它也写进 `all-checks` 的 `needs`。
- PR 上只自动跑几分钟内能完的快检查。编组件和后面整套测试要 ModAVD 组织的 `core-contributors` 或 `maintainers` 成员在运行页点「Review deployments」批准 `full-ci`，没批准之前 `all-checks` 不会通过；每推一次都要重新批准。先把快检查弄绿、准备交验了再请人批准，没有成员明确授权，AI 工具不替人批准。合并队列、main 和每周定时不用批准。

## issue 和发版

- issue 开在 [ModAVD/ModAVD](https://github.com/ModAVD/ModAVD/issues)，不开在这里。PR 正文单独写一行 `Refs ModAVD/ModAVD#<编号>`，不写 `Fixes`、`Closes`。
- 用户看得见的改动带 `changelog.d/<名字>.<feat|fix|change|remove>.md`，正好两行：先中文、再英文。CI 会检查格式和字数，规则见 [changelog.d/README.md](changelog.d/README.md)。
- main 的检查通过、合并队列也空了，CI 就自动建 `vX.Y.Z` tag 并发布，见[发版](README.md#发版)。不用改版本号，也不用手动推 tag；tag 建好就不能改也不能删。
