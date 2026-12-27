# Android CI checks / 安卓 CI 测试

The first batch boots a **fresh API 37 x86_64 AVD** with KVM and runs a freestanding AArch64 ELF through the **program runner and bridge from the same workflow's pinned component**. It compares all five results against an independent host calculation; a deliberately flipped expected bit must be rejected. The guest waits while the check reads the live executable and library mappings. It does not change the default Android native bridge, execute a system-wide APK, or start a game.

第一批只证实开机和显式运行器的实测值。组件压缩包不变，先逐文件核对固定摘要；模拟器内再核运行器和桥的摘要、CPU 属性以及实际进程映射。它不等于验证了应用安装、系统默认桥或游戏。

## Running / 怎么跑

PRs touching these checks use the existing Checks workflow, as do the weekly run and manual dispatch. The Android job downloads the previously verified component; it never rebuilds it. On a separate disposable Linux x86_64 host with Google Android SDK, KVM, Clang and lld, boot an API 37 emulator, set `ANDROID_SERIAL` to that emulator and use:

```sh
clang --target=aarch64-linux-android -fuse-ld=lld -nostdlib -static -Wl,-e,_start tests/android/probe.S -o /tmp/probe
python3 -I tests/android/run.py --component /path/to/modavd-digitalis-VERSION.zip --probe /tmp/probe --seed 19 --report /tmp/android.json
```

Use a new AVD per run. The script refuses to reuse its guest directory. CI records the SDK image ID, seed, ABI, hashes, expected and actual output, and a negative control. A missing image, KVM, result or mapping is an error, not a pass. There is no automatic retry.

## Extending / 怎么加用例

`coverage.py` enumerates named exports in the pinned ARM64 ABI descriptions and callable entries in the ARM64→x86_64 trampoline tables for the component's proxy libraries, **after patches**. An export resolving is not evidence that it forwarded its arguments or returned the right value. Those have separate `resolve:` and `forward:` keys. Device and JNI scenarios have their own keys; generated extension-specific dispatch needs independent coverage as its tests land.

新增用例必须在实测并比较期望值后才写入结果，随后从 `not-yet-tested.txt` 删除对应条目，给该类加一个故意改错的对照。CI 比对本次构建的清单、结果和未测名单，名单外漏项、已测但没从名单删掉、名单增长都报错。第一批留下的条目不是跳过的“通过项”。改动组件或新增入口时要同步补测。
