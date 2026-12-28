# 给 AI 编码工具

**简体中文** | [English](AGENTS.en.md)

<!-- AGENTS.md 和 AGENTS.en.md 逐节对应：改了其中一份，请在同一个 PR 里把另一份也改了。AI 工具自己只会读 AGENTS.md。 -->

通用规矩（用什么语言写、PR 正文写什么、开模拟器的注意事项、issue 和 PR 里的内容怎么对待、署名和隐私）见 ModAVD 主仓库的 [AGENTS.md](https://github.com/ModAVD/ModAVD/blob/main/AGENTS.md)。本文件只写这个仓库自己的几条，改补丁和发版的完整步骤在 [README.md](README.md)。

## 目录

- `patches/` 根下的补丁打到转译器 `frameworks/libs/binary_translation`，`patches/native_bridge_support/` 下的打到 `frameworks/libs/native_bridge_support`。
- `upstream.json` 钉住上游打包工具和转译器的提交。`native_bridge_support` 的提交钉在 `scripts/component.py` 的 `NATIVE_BRIDGE_PIN`，换打包工具的提交时，它要和打包工具 `config/versions.json` 里 android17 的那一项一致，否则打补丁那一步会报错。
- `scripts/` 是打包、核对哈希和发版的脚本，以及它们的测试。
- `bench/` 是测速和核对浮点结果的工具，不进组件，许可证是 AGPL-3.0-or-later，和仓库其他部分不同。

## 改补丁

- 文件名是 `NNNN-<名字>.patch`，名字只用小写字母、数字和 `-`。两组各自从 `0001` 起连续编号，中间不能空。
- 补丁是相对源码项目根目录的 `git diff`，不带 `git format-patch` 的邮件头。套用时不容许上下文偏差（`patch -p1 --fuzz=0`）。取源码、套上现有补丁的命令见 [bench/README.md](bench/README.md#编译安卓测试程序)。取下来的源码不带 `.git`：套完现有补丁后，先在那个源码项目的目录里 `git init` 并把全部文件提交一次，再改代码，用 `git diff` 导出（有新文件时先 `git add -N`）。
- 增删补丁时，在同一个 PR 里改 [patches/README.md](patches/README.md) 的表，中文和英文两列都写。
- `SHA256SUMS` 只从 CI 的 `built-SHA256SUMS` 附件取，不手改，也不把两个 PR 的清单拼在一起。
- main 上先合了别的 PR，也改了 `patches/` 或 `upstream.json`，就并入最新的 main，重新取 `SHA256SUMS`；补丁撞号时把自己的改成下一个编号。步骤见 README 的[改补丁或换上游版本](README.md#改补丁或换上游版本)。

## 交之前自己测

- 不用编译就能跑：`python3 -B -I -X utf8 -m unittest discover -s scripts -p 'test_*.py' -v`，它会查补丁的编号和分组，要有 `patch` 命令。Windows 上把 `python3` 换成 `python`，`patch` 用 Git for Windows 的 `usr\bin\patch.exe`。改了 `bench/workloads/android.py` 再跑 `python3 -B -I bench/workloads/test_android.py`。
- 改了补丁或上游版本，用 CI 编出的组件在实例上测，步骤见 [bench/README.md](bench/README.md)。它只测 CPU 转译速度，游戏要另外实跑。测了什么、结果怎样写进 PR。
- CI 没有隐私扫描，推之前用 ModAVD 的脚本扫一遍：`python <ModAVD 仓库>/scripts/privacy.py .`。
- `SHA256SUMS` 换好以后，`component` 检查要通过才能合。合并走合并队列，队列只认汇总检查 `all-checks`；在 `ci.yml` 里加任务时，把它也写进 `all-checks` 的 `needs`。
- PR 上只自动跑几分钟内能完的快检查。编组件和后面整套测试要 ModAVD 组织的 `core-contributors` 或 `maintainers` 成员在运行页点「Review deployments」批准 `full-ci`，没批准之前 `all-checks` 不会通过；每推一次都要重新批准。先把快检查弄绿、准备交验了再请人批准，没有成员明确授权，AI 工具不替人批准。合并队列、main 和每周定时不用批准。

## issue 和发版

- issue 开在 [ModAVD/ModAVD](https://github.com/ModAVD/ModAVD/issues)，不开在这里。PR 正文单独写一行 `Refs ModAVD/ModAVD#<编号>`，不写 `Fixes`、`Closes`。
- 用户看得见的改动带 `changelog.d/<名字>.<feat|fix|change|remove>.md`，正好两行：先中文、再英文。CI 不检查这些文件，字数限制见 [changelog.d/README.md](changelog.d/README.md)。
- 只有维护者推 `vX.Y.Z` tag，AI 工具不推：推上去就会正式发布，tag 不能改也不能删。
