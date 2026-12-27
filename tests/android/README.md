# Android CI checks / 安卓 CI 测试

The first batch boots a **fresh API 37 x86_64 AVD** with KVM and runs a freestanding AArch64 ELF through the **program runner and bridge from the same workflow's pinned component**. It compares all five results against an independent host calculation; a deliberately flipped expected bit must be rejected. The guest waits while the check reads the live executable and library mappings. It does not change the default Android native bridge, execute a system-wide APK, or start a game.

第一批只证实开机和显式运行器的实测值。组件压缩包不变，先逐文件核对固定摘要；模拟器内再核运行器和桥的摘要、CPU 属性以及实际进程映射。它不等于验证了应用安装、系统默认桥或游戏。

## Running / 怎么跑

PRs touching these checks use the existing Checks workflow, as do the weekly run and manual dispatch. The Android job downloads the previously verified component; it never rebuilds it. On a separate disposable Linux x86_64 host with Google Android SDK, KVM, Clang and lld, boot the exact API 37.0 Google APIs x86_64 emulator, set `ANDROID_SERIAL` to that emulator, and export `ANDROID_TEST_SDK_JSON` using sdk_receipt.py and the SDK installed/catalog listings as in ci.sh, then use:

```sh
clang --target=aarch64-linux-android -fuse-ld=lld -nostdlib -static -Wl,-e,_start tests/android/probe.S -o /tmp/probe
python3 -I tests/android/run.py --component /path/to/modavd-digitalis-VERSION.zip --probe /tmp/probe --seed 19 --report /tmp/android.json
```

Use a new AVD per run. The script refuses to reuse its guest directory. PR CI uses system-images;android-37.0;google_apis;x86_64. The weekly run also tests the newest API 37 Google APIs x86_64 package in a separate matrix job; that job never runs on PRs. CI records the SDK image ID, installed image and emulator revisions, seed, ABI, hashes, expected and actual output, and a negative control. A missing image, KVM, result or mapping is an error, not a pass. There is no automatic retry.

## Coverage accounting

The denominator is generated from the exact patched build tree, not just the upstream ABI list:

- `resolve:` lists advertised ARM64 ABI symbols. `forward:` lists callable static dispatch, including Digitalis extra registrations that replace a missing/bad primary in ProxyLibraryBuilder. A chained override stays under its existing function's key. Each shipped proxy must have callable entries.
- `var:` comes from `KnownVariable` (including environ, SL/XA IID and media-key slots); its future test must verify the pointer value, not call a function. `proc:` includes both upstream EGL/Vulkan dynamic dispatch and Digitalis kAngleProcs.
- `itf:` lists each interface method registered by OpenSL ES and OpenMAX AL, including custom callback wrappers. `jnienv:` lists all functions in the JNIEnv API JSON; neither interface dispatch is inferred from exported symbols. Device scenarios have an additional explicit list.
- The libc/libm guest stubs deliberately register only a subset of libc/libm's exported functions. Merely adding a host-side extra table cannot intercept an ordinary guest implementation: its ARM64 stub needs an `INIT_INTERCEPTABLE_STUB_FUNCTION` call. CI writes **every unregistered supplement and the reason** to `android-unregistered-extras.tsv`; the current pin has 32 libc and 15 libm extras without that registration. The 12 chained libc pthread overrides do have registered, working primary entries. They remain pending forwards. An unregistered extra for another library, or an unreachable chained override, is an inventory error rather than a silent omission.

Each new coverage key must either be in the independent value receipt and `checked.txt`, or be explicitly pending. Both sets must match the generated denominator exactly, without overlap. Against the base commit, checked keys must still be checked (never returned to pending), and device scenario names may not disappear. A newly discovered item may enter the pending list only if it was absent from the previous combined checked/pending denominator and is present in the new source-derived inventory. A removed pending item is not proof of success. This lets corrections add real omissions, but does not permit previously verified results to be relabelled as pending. The first-batch receipt claims only the two actual boot/program keys. CI's baseline policy tests cover new items, reopening checked cases, and deleting device scenarios.

覆盖分母取实际编译的已打补丁源码：补充表注册、ANGLE 动态入口、OpenSL ES/OpenMAX AL 接口方法及 JNIEnv 全表分别计入；数据变量另列 `var:`，将来要核指针值。libc/libm 中未由 guest stub 的 INIT 登记的补充项逐名输出在 `android-unregistered-extras.tsv`，不会被误当作已核对。待测名单允许新增源码证明的漏项，但 `checked.txt` 中上一版已核对的项目必须继续通过、不能回待测；`device-scenarios.txt` 不许删行。CI 对名单外缺项、名存实测、删除场景、已核项回退均判失败。合法新增不是通过。

In batch 2 the MAXAL inventory also includes Digitalis's extra GetInterface wrapping (XADynamicInterfaceManagement, XASeek and XAPrefetchStatus); all named SLES callback overrides must match a registered interface method. `javavm:` is generated from WrapJavaVM's five registrations. JVMTI is not part of this Android app/NDK/JNI boundary; the optional agent/debugger interface is outside this denominator, not implicitly passed.

An item genuinely removed from pinned sources must be listed in `retired.tsv` (key, TAB, nonempty reason). New retirements must correspond exactly to a disappearance from the previous denominator; a retired item cannot still be present, and historical retirement records cannot be changed or deleted. This applies to both pending and checked items. On a PR the baseline is the first parent of the actual checked-out GitHub merge commit (not the event's potentially stale base SHA).

实际安装版本以 package.xml 的 localPackage revision 为准，与 sdkmanager --list_installed 交叉校验；远端目录宣告及 source.properties 另记，差异不冒充实际已装版本。

## Android app shard (batch 2)

The fixed and scheduled-latest images now use two independent KVM jobs, each downloading the same component artifact: `boot` retains the freestanding explicit-runner test; `app` uses only a newly created SDK debug AVD's documented writable-system / adb root / adb remount path. It checks the stock identity first, copies exactly the verified component paths (plus the narrow stock binfmt-runner compatibility path used by the Manager), installs the corresponding Android file contexts, changes the unique native bridge build property and reboots. It does not change SELinux policy, invoke a separate verity command, or touch a physical device. The ordinary SDK remount on this disposable userdebug image itself reports verity disabled and overlayfs enabled; that real receipt is retained. A normal remount failure is reported rather than worked around. The app shard has 4 GiB RAM and the current official SDK `-gpu software` mode (see https://developer.android.com/studio/run/emulator-acceleration); the deprecated swiftshader_indirect mode repeatedly aborted native x86_64 surfaceflinger in mapper.ranchu.so during region sampling. The boot shard retains its prior rendering mode. Receipts record the requested mode and emulator log; a software-backend pass is not evidence that the old indirect graphics configuration passed. The app shard it waits for stable platform services and records failures immediately, without retrying a failed case. Verify the default bridge from the actual zygote's namespace hashes, live maps, property and binfmt interpreter hash before doing any APK testing: a stock-translator result is never credited to Digitalis.

`app/build.sh` builds our Apache-2.0 fixture APK from source with the pinned SDK tools and an ARM64-only JNI library (ELF machine and actual APK ABI checked in CI). Signing is a disposable CI identity. Activity launch produces a numeric marker and is checked alongside ABI and live maps. Each JNI scenario is launched separately via instrumentation, so an application crash or wrong result does not skip the following cases. Type tests marshal Java → native → Java → native → Java, verify distinct callback inputs and typed returns, and test object/UTF, void, overflow into stack arguments, dynamic registration, a native-created attached thread and the translation of pending exceptions. The full upstream JNI/NDK suites and per-function API mocks remain for batch 3.

Each shard writes an independent receipt with `entry`, `expected`, `actual` and `status`, and the SDK revisions. The summary requires both shard identities, exactly one result per assigned entry and the identical installed SDK identity, then compares the actual typed values independently. It lists missing/failing items even if a job crashed. In CI the identical summary executable is rerun with each measured result corrupted, requiring an actual value-mismatch error and exit 1 each time. `checked.txt` describes required measurements, not self-reported passes. Nothing becomes checked if the value or actual bridge evidence is absent.

