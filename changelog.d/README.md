# 更新说明 / Release note lines

用户看得见的改动，在同一个 PR 里往这个文件夹加一个文件。只动开发、测试、CI、文档的 PR 不用加。

- 文件名：`<名字>.<feat|fix|change|remove>.md`。名字用小写字母、数字、`-`、`_`，不和已有的重复，例如 `210-resize-crash.fix.md`。
- 正好两行：第一行中文，不超过 60 字；第二行英文，不超过 120 个字符。都不能有 `--`。写用户会看到的结果。
- 要指向 issue，在第一行行尾写全称：`(ModAVD/ModAVD#210)`。
- 已经发过版的文件不改中文那一行，也不重复用它的名字。

这个仓库的 CI 不检查这些文件，超过字数要到 ModAVD 整包发版时才报错，提交前请自己数一下。条目写进本组件的 Release，也写进 ModAVD 整包公告末尾的「组件更新」。完整写法见 [ModAVD 的 changelog.d/README.md](https://github.com/ModAVD/ModAVD/blob/main/changelog.d/README.md)。

---

A change that users can see adds one file here, in the same pull request. Pull requests that only touch development, tests, CI or documentation need none.

- File name: `<name>.<feat|fix|change|remove>.md`. The name uses lowercase letters, digits, `-` and `_` and is not taken yet, for example `210-resize-crash.fix.md`.
- Exactly two lines: Chinese first, at most 60 characters; then English, at most 120 characters. Neither may contain `--`. Say what users will notice.
- To point at an issue, end the first line with its full name: `(ModAVD/ModAVD#210)`.
- Do not change the Chinese line of a file that has been released, and do not reuse its name.

The CI of this repository does not check these files. A line that is too long only fails when the ModAVD package is released, so count before you commit. The lines go into this component's Release and into "Component updates" at the end of the ModAVD package announcement. The complete rules are in [ModAVD's changelog.d/README.md](https://github.com/ModAVD/ModAVD/blob/main/changelog.d/README.md).
