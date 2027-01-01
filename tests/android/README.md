# Android CI checks / 安卓 CI 测试

The first batch boots a **fresh API 37 x86_64 AVD** with KVM and runs a freestanding AArch64 ELF through the **program runner and bridge from the same workflow's pinned component**. It compares all five results against an independent host calculation; a deliberately flipped expected bit must be rejected. The guest waits while the check reads the live executable and library mappings. It does not change the default Android native bridge, execute a system-wide APK, or start a game.

第一批只证实开机和显式运行器的实测值。组件压缩包不变，先逐文件核对固定摘要；模拟器内再核运行器和桥的摘要、CPU 属性以及实际进程映射。它不等于验证了应用安装、系统默认桥或游戏。

## Running / 怎么跑

PRs touching these checks use the existing Checks workflow, as do the weekly run and manual dispatch. The Android job downloads the previously verified component; it never rebuilds it. On a separate disposable Linux x86_64 host with Google Android SDK, KVM, Clang and lld, use the same SDK installation, emulator and artifact paths as CI. **Use a fresh AVD per shard** and never use a real device or existing personal AVD. The complete CI path can be reproduced with the following environment (adjust the SDK and the verified component ZIP path):

```sh
export RUNNER_TEMP="$(mktemp -d)"
export ANDROID_HOME=/path/to/android/sdk
export GITHUB_RUN_ID=19 GITHUB_EVENT_NAME=workflow_dispatch
export GITHUB_SHA="$(git rev-parse HEAD)"
mkdir -p "$RUNNER_TEMP/component" "$RUNNER_TEMP/android-apk"
cp /path/to/modavd-digitalis-VERSION.zip "$RUNNER_TEMP/component/"
# Builds the ARM64-only app fixture from source for the app shard:
bash tests/android/app/build.sh "$RUNNER_TEMP/android-apk"
# Each invocation starts a new official disposable AVD. Run one of:
ANDROID_IMAGE_MODE=fixed ANDROID_SHARD=boot ANDROID_SERIAL=emulator-5560 bash tests/android/ci.sh
# For app, create a DIFFERENT new RUNNER_TEMP and copy the same verified ZIP;
# build its APK as above before invoking:
ANDROID_IMAGE_MODE=fixed ANDROID_SHARD=app ANDROID_SERIAL=emulator-5560 bash tests/android/ci.sh
```

The driver sets `ANDROID_TEST_GPU_MODE=software`, uses `-gpu software -memory 4096 -feature GLDirectMem,HasSharedSlotsHostMemoryAllocator -verbose`, and writes the actual emulator log to the receipt directory. For manual direct invocation, keep those same flags, set `ANDROID_TEST_GPU_MODE=software`, capture installed/catalog SDK listings, export `ANDROID_TEST_SDK_JSON` using sdk_receipt.py, and keep the raw emulator log next to the receipt. The boot shard runs `run.py --component ... --probe ... --seed ... --report ...` after compiling probe.S with Clang's aarch64-linux-android target and verifying its static ELF; the app shard runs `app_check.py --component ... --apk ... --report ...` on a fresh documented writable SDK AVD. Prefer ci.sh to avoid missing any required evidence.

中文：只在另一台一次性 Linux 测试机或 GitHub runner 上复跑。每个分片使用独立临时目录及新 AVD，使用同一份通过 SHA256SUMS 校验的组件 ZIP；app 分片先运行 app/build.sh 生成 ARM64 APK。ci.sh 自动设 GPU 变量、两个 feature、verbose 日志，记录 SDK 版本和健康回执，分别以 ANDROID_SHARD=boot/app 运行。不要对个人设备或已有实例使用 app 分片的可写系统流程。
Use a new AVD per run. The script refuses to reuse its guest directory. PR CI uses system-images;android-37.0;google_apis;x86_64. The weekly run also tests the newest API 37 Google APIs x86_64 package in a separate matrix job; that job never runs on PRs. CI records the SDK image ID, installed image and emulator revisions, seed, ABI, hashes, expected and actual output, and a negative control. A missing image, KVM, result or mapping is an error, not a pass. There is no automatic test retry. The bounded SDK adb root and adb unroot reconnect helper makes at most five attempts on a restart-related transport drop or the previous adbd still answering with the old UID. Each call retains every actual outcome; refusal, unrelated errors and exhausted attempts still fail. Root and unroot must verify UID 0 and 2000 respectively.

## Coverage accounting

The denominator is generated from the exact patched build tree, not just the upstream ABI list:

- `resolve:` lists advertised ARM64 ABI symbols. `forward:` lists callable static dispatch, including Digitalis extra registrations that replace a missing/bad primary in ProxyLibraryBuilder. A chained override stays under its existing function's key. Each shipped proxy must have callable entries.
- `var:` comes from `KnownVariable` (including environ, SL/XA IID and media-key slots); the resolver reads what the variable points at and compares it. `proc:` includes both upstream EGL/Vulkan dynamic dispatch and Digitalis kAngleProcs.
- `itf:` lists each interface method registered by OpenSL ES and OpenMAX AL, including custom callback wrappers. `jnienv:` lists all functions in the JNIEnv API JSON; neither interface dispatch is inferred from exported symbols. Device scenarios have an additional explicit list.
- The libc/libm guest stubs deliberately register only a subset of libc/libm's exported functions. Merely adding a host-side extra table cannot intercept an ordinary guest implementation: its ARM64 stub needs an `INIT_INTERCEPTABLE_STUB_FUNCTION` call. CI writes **every unregistered supplement and the reason** to `android-unregistered-extras.tsv`; the current pin has 32 libc and 15 libm extras without that registration. The 12 chained libc pthread overrides do have registered, working primary entries. They are measured through guest programs (`derived.tsv`). An unregistered extra for another library, or an unreachable chained override, is an inventory error rather than a silent omission.

Each coverage key is in exactly one of three lists: checked (an independent value receipt in this run and a line in `checked.txt`), pending (`not-yet-tested.txt`) or not tested (`not-tested.tsv`). Together they must match the generated denominator exactly, without overlap. Against the base commit, checked keys must still be checked unless genuinely returned to pending with evidence (below) or retired from the source. Device scenario names may not disappear unless their actual retirement is recorded. A newly discovered item may enter the pending list only if it was absent from the previous combined checked/pending denominator and is present in the new source-derived inventory. A removed pending item is not proof of success.

`not-tested.tsv` holds what this suite will not measure: platform-internal libraries and C++ names an app cannot reach, Vulkan commands of other platforms, OpenSL ES interfaces that Android never hands out, and obsolete upstream cases. Each row is an exact name or a prefix ending in `*`, the number of names it covers, a check value and the reason. The check value of a prefix is a hash of the names it covers, so a name that a source update adds, drops or replaces is reported instead of slipping in unseen. A key that was ever checked can never move here, also not after a return to pending (`returned.tsv`). These keys are counted apart and are not tested.

If a previously verified key is actually unstable or the old fixture was discovered to have passed without measuring, append a row to `returned.tsv` (key, TAB, nonempty reason, TAB, GitHub Actions run or job URL for the failing or invalid evidence), move the key from checked to pending, and adjust the specific measurement plan to leave that case pending. Keep it in the source-derived denominator. A journal entry alone cannot waive a still-declared test, a current bad or missing receipt, a platform-health failure, or removal of a device scenario. Entries must exactly match a real checked-to-pending transition against the base; past entries cannot be changed/deleted. A later recheck must meet the original acceptance and a later regression requires new evidence. The reviewer can inspect the referenced CI; the policy checks URL shape and transition, not remote availability. CI separately reports newly returned items, total historical events, and formerly returned keys still pending. Weekly/manual runs without a base do not invent transitions.

Summary counts split resolution-only, fake-host ABI, upstream suite/cases, app scenarios, boot/explicit program, and any other actual named checks. These are disjoint measured-key counts (an aggregate upstream key may encompass several separate case receipts); resolution proves symbol identity only, not a call. A returned key is pending, not a pass.

覆盖分母取实际编译的已打补丁源码：补充表注册、ANGLE 动态入口、OpenSL ES/OpenMAX AL 接口方法及 JNIEnv 全表分别计入；数据变量另列 `var:`，核它指向的内容。libc/libm 中未由 guest stub 的 INIT 登记的补充项逐名输出在 `android-unregistered-extras.tsv`，不会被误当作已核对。待测名单允许新增源码证明的漏项，但 `checked.txt` 中上一版已核对的项目必须继续通过，除非按下文追加真实退回记录或源头确实退休；`device-scenarios.txt` 不许无记录删行。CI 对名单外缺项、名存实测、删除场景、无记录的已核项回退均判失败。合法新增或退回不是通过。

`not-tested.tsv` 是「不测」名单：应用够不着的系统内部库和内部符号、别的平台的 Vulkan 函数、安卓拿不到的 OpenSL ES 接口、过时的上游用例。每行写条目（或以 `*` 结尾的前缀）、覆盖条数、校验值和原因。前缀的校验值是所覆盖名字的哈希，名字有增、有减、有替换都会报红。已测、待测、不测三份加起来必须正好等于全部、互不重叠；测过的不许移进来，先退回待测（`returned.tsv`）再移也不行；不测的不算通过。

In batch 2 the MAXAL inventory also includes Digitalis's extra GetInterface wrapping (XADynamicInterfaceManagement, XASeek and XAPrefetchStatus); all named SLES callback overrides must match a registered interface method. `javavm:` is generated from WrapJavaVM's five registrations. JVMTI is not part of this Android app/NDK/JNI boundary; the optional agent/debugger interface is outside this denominator, not implicitly passed.

An item genuinely removed from pinned sources (or an intentionally retired device scenario) must have an append-only event in `retired.tsv` (key, TAB, retired or restored, TAB, nonempty reason; legacy two-column rows mean retired). A new retirement must correspond exactly to a disappearance from the previous denominator. When an active retirement returns, append a restored event with a reason; the restored key must again be in the actual denominator and either measured or pending. Historical events cannot be changed or deleted; no event may make a still-exported item optional. This applies to both pending and checked items. On a PR the baseline is the first parent of the actual checked-out GitHub merge commit (not the event's potentially stale base SHA).

实际安装版本以 package.xml 的 localPackage revision 为准，与 sdkmanager --list_installed 交叉校验；远端目录宣告及 source.properties 另记，差异不冒充实际已装版本。

## Android app shard (batch 2)

The fixed and scheduled-latest images now use two independent KVM jobs, each downloading the same component artifact: `boot` retains the freestanding explicit-runner test; `app` uses only a newly created SDK debug AVD's documented writable-system / adb root / adb remount path. It checks the stock identity first, copies exactly the verified component paths (plus the narrow stock binfmt-runner compatibility path used by the Manager), installs the corresponding Android file contexts, changes the unique native bridge build property and reboots. It does not change SELinux policy, invoke a separate verity command, or touch a physical device. The ordinary SDK remount on this disposable userdebug image itself reports verity disabled and overlayfs enabled; that real receipt is retained. A normal remount failure is reported rather than worked around. Both shards use the supported SDK software renderer, 4 GiB RAM and the experimentally verified `-feature GLDirectMem,HasSharedSlotsHostMemoryAllocator -verbose` configuration. The native API 37 mapper *requires* the DMA extension: its fatal-if assertion condition is true when the DMA flag is missing. In the stock-AVD fork-only diagnostic matrix (SDK emulator 37.3.10, API 37.0 Google APIs x86_64 revision 8), both renderer controls disabled both gfxstream features automatically, did not report the extension and reproduced the native SurfaceFlinger assertion. With both features explicitly enabled, each rendering mode kept all three platform PIDs stable, had empty crash buffers and reported the DMA, direct-memory and shared-slot extension tokens in the guest GLES list. This was an SDK environment result independent of Digitalis; the temporary diagnostic workflow is not part of this PR. CI requires the raw final `gfxstreamFeature` values (both 1) and the enabled override lines from the actual verbose emulator log, and verifies all three extension tokens in raw `dumpsys SurfaceFlinger` output. For each boot, including the stock boot before installing the bridge and any planned reboot, the receipt records the SurfaceFlinger, system_server and zygote64 PIDs and boot ID at start and end, plus both crash buffers and guest extension dumps. The full process snapshot (PID, PPID, NAME, ARGS), clock/boot ID and raw Zygote log accompany each endpoint. Identify only the unique init-owned primary zygote, require system_server to be its child and SurfaceFlinger to be uniquely init-owned. A second zygote-named process counts as a normal fork only if its PPID is the same primary and that primary logged its exact child PID; unknown candidates, a second primary or a changed main PID fail. This is needed because a just-forked app is still named `zygote64` until it specializes. Its fork can reach the log a moment after it is in the process table: if that record is all that is missing, only the Zygote log is read again, at most three times at one-second intervals, and the last one is kept as the evidence. The process table is not taken again, and a record that never comes still fails. Before an intentional reboot, the earlier boot's health evidence must pass and is retained; the next boot must have a different boot ID. `adb reboot` itself may lose the connection before the answer arrives, which alone is not a failure: only the new boot ID proves the restart, and without it the shard fails after 360 seconds. Any other `adb reboot` error fails at once. A crash before the bridge-install reboot cannot disappear into the next boot's results. Missing evidence, changed PID or any platform crash is an environment failure, not a passed ARM value. A target/fixture error with a stable platform is reported separately. The app shard waits for stable platform services and records failures immediately, without retrying a failed case. Verify the default bridge from the actual zygote's namespace hashes, live maps, property and binfmt interpreter hash before doing any APK testing: a stock-translator result is never credited to Digitalis.

`app/build.sh` builds our Apache-2.0 fixture APK from source with the pinned SDK tools and an ARM64-only JNI library (ELF machine and actual APK ABI checked in CI). Signing is a disposable CI identity. Activity launch produces a numeric marker and is checked alongside ABI and live maps. Each JNI scenario is launched separately via instrumentation, so an application crash or wrong result does not skip the following cases. Type tests marshal Java → native → Java → native → Java, verify distinct callback inputs and typed returns, and test object/UTF, void, overflow into stack arguments, dynamic registration, a native-created attached thread and the translation of pending exceptions. The pinned upstream suites and per-function ABI mocks are covered separately below.

第 2 批通过真实默认桥、ARM64 APK 和 14 个 JNI 场景。app 分片先核原版 AVD 健康，再装同次 CI 组件，用 SDK 官方可写系统和 adb root/remount 流程，不改 SELinux 策略；核 zygote 实际映射、文件摘要、属性和 binfmt。每一次计划重启前封存健康回执，重启后再次核对。所有分片先核宿主实际 GLDirectMem 与 HasSharedSlotsHostMemoryAllocator 均为 1，客体 GLES 扩展齐全；主进程 PID/父子关系、启动 ID、崩溃缓冲都必须成立。第 3 批还核真实客体的 sys.system_server.start_count 在每段起止均为 1，检查系统进程 Java fatal/Watchdog 日志，避免在首个快照前已发生重启却漏判。boolean 同时核 true→false、false→true，栈传参保留宽类型并加窄类型和浮点混排。每项的值和故意改错结果都必须由汇总核对。
Each shard writes an independent receipt with `entry`, `expected`, `actual` and `status`, and the SDK revisions. The summary requires every assigned shard identity, exactly one result per assigned entry and the identical installed SDK identity, then compares the actual typed values independently. It lists missing/failing items even if a job crashed. In CI each measured result is deliberately corrupted and must fail the same value comparator; independent full CLI invocations must also reject the corrupted representatives with exit 1. `checked.txt` describes required measurements, not self-reported passes. Nothing becomes checked if the value or actual bridge evidence is absent.



## Pinned upstream suites and mock forwarding (batch 3)

The component job exports the **same patched upstream test source tree**, the pinned AOSP googletest sources and the source manifest, separately from the shipping ZIP. The hosted NDK job builds the original jni_tests, tests_apk and dynamic ARM64 ndk_program_tests sources. The small JNI instrumentation adapter records every actual assertion from the unchanged upstream Java source and compares it against independent host expectations. The APK adapter calls the original native GTest runner one case at a time (exact source list checked by upstream VerifyTestList), retaining actual XML and app maps. The program shard runs the actual ARM64 dynamic binary as the ordinary SDK shell, verifies the compiled case list and the binary hash, and runs each case once in an isolated timed process. Disabled or skipped cases remain visible; a zero exit without the expected executed testcase does not pass. The test-only APK uses a normal supported target SDK; no low-target or platform access bypass is performed. Failures (including obsolete upstream assumptions) are recorded rather than erasing any case. Each of the three suites runs in a separate disposable SDK AVD, with the same strict default bridge proof and pre-reboot health gates.

The first complete run of these upstream fixtures ([Checks 52256504143](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52256504143), head 8c22df1) measured 9/9 JNI methods, 9/11 APK cases and 98/99 dynamic NDK cases. The APK and program GTest inventories are tracked by original per-case IDs (from the actual pinned sources, not a manually shortened list). Of the 107 GTest cases that passed, 106 are independent required measurements; `Arm64CpuFeatures.getauxval_AT_HWCAP2` returns at once under any bridge but libndk_translation, so its pass checks nothing. It and the three other cases that are not run are in `not-tested.tsv`, with their exact evidence and reason in `upstream/deferred.tsv`: the API 37 greylisted-library lookup, system-library symbol assertion and the upstream-disabled signal/semaphore case (adb exit 158, no completed GTest XML). They are not run, not silently skipped or treated as known-correct. The two whole-suite items `app:ndk-tests-apk` and `program:ndk-program-tests-dynamic` hold when every case of their suite that is run holds; `derived.py` computes them from the same receipts. Their original failing CI run and raw receipts remain linked; no expectation or platform policy was changed. A new source case must enter the real pending or checked inventory, and each required case must still have a successful raw measured receipt. Remove a deferral only once the case can be measured under its original expectation.

`derived.tsv` lists forwards that another case of the same run really calls and checks: 13 libc functions through the dynamic NDK program (`pthread_create`, `setjmp`, `fork`, `malloc`), 24 through the D12 program (`sigsetjmp`, `realloc`, `pthread_setname_np`) and four entries with a stub through host unit tests of the component job. Each row names the cases, the function they call and what they establish, including what they do not: `free` and the interceptor stub have no result to compare. The summary takes the result from the receipts of those cases in the run at hand, and the component job checks that their source still calls the function. Both programs run only in the default translation mode on Android.

The separate ARM64 dynamic resolver checks **5,541 advertised symbol names of 20 libraries** without calling them: 2,104 of libc, libm and libandroid, and 3,437 of 17 more libraries that an application can open. Each actual address must be nonzero and `dladdr` must identify the corresponding library; the request list is checked against the exact patched build inventory and its guest hash. This only credits resolution, not invocation.

The resolver also reads the contents of 257 exported variables. The expected contents are in `upstream/variables.tsv`, taken from the AOSP sources with their commits: 162 strings and 94 interface IDs of 16 bytes. `environ` has no fixed contents, so the probe sets a variable and requires its entry in this very list, at the address that `getenv` returns. The names of the 17 libraries and all the variables were registered from run [52621461148](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52621461148), where 3,693 of 3,694 matched. Every run looks them up again, and a name that is missing or differs fails.
The remaining name was `JNI_OnLoad` in `libwebviewchromium_plat_support`. The old
ARM64 stub did not export it. In a separate Android 17 instance the same resolver
loaded each stub by path. It found 17 of 18 names in the old stub and all 18 in
the updated one, with each address in the expected module. The regular check
opens the installed library by name and requires all 18 lookups. The C9 test
below checks the call to a local host function independently.
A name that is still pending is a **candidate**: it is looked up too, but its result can neither pass nor fail the run until it moves to `checked.txt` and `upstream/resolve-selected.txt`. `resolve-candidates.tsv` in the artifact says for each candidate whether it matched. Every library has a process of its own, because the bridge stops the process when the host has no library of that name.

The mock generator reads the actual patched trampoline registration tables and requires the explicit selected inventory to match exactly. It generates per-function C++ fake host targets in the host test library, with two distinct raw AArch64 argument register sets, recorded host arguments and independent raw return-register expectations. A separate hosted job runs each generated case once, and the final Android summary reconstructs each value from raw test output. This batch selects 477 normal scalar/pointer `GetTrampolineFunc` rows (libc 61, libm 2, libandroid 414). It checks the precise registered marshalling template; these are synthetic host targets, not claims about real library side effects or symbol resolution. The expected values follow the signature in the same registration table, so a signature copied wrongly into that table is not caught here, but by `upstream/signatures.py` below. No selected row uses a double or passes an argument on the stack. Custom/explicit thunks, chained overrides, JNIEnv-specific paths, callbacks, structs and varargs remain in the explicit pending list until dedicated fixtures exercise them. No mock source or test artifact enters the shipped component; pinned hashes must still reproduce.

符号解析共查 20 个应用能打开的库的 5,541 个名字，并读 257 个导出变量的内容。期望值取自 AOSP 源码（`upstream/variables.tsv`，带提交号），`environ` 核对和 `getenv` 看到的是同一份。后加的 17 个库和全部变量按运行 52621461148 登记，3,694 条里对上 3,693 条。剩下的 `libwebviewchromium_plat_support` 的 `JNI_OnLoad` 在旧 ARM64 空壳中没有导出。在独立的 Android 17 实例上用同一程序按路径分别打开新旧库，旧库查到 17 个名字，新库 18 个都能查到，地址也都落在各自的库里。常规检查按库名打开已安装的版本，18 个都必须通过。调用参数和返回值另由下文的 C9 模拟宿主核对。还在待测的名字也会查，逐条结果在 `resolve-candidates.tsv`。

第三批首轮实测：上游 JNI 9/9，APK 9/11，动态 NDK 98/99；两套 GTest 通过 107 条，其中 106 条独立验值；`getauxval_AT_HWCAP2` 在 Digitalis 下一开始就返回，什么也没核，和未完成的整套场景、三条未解决用例一起留在待测名单（见 upstream/deferred.tsv，含失败原因及原 CI 链接）。没有改原判据、放宽系统访问权限或新增功能用例。

`upstream/signatures.py` compares the 3,560 ordinary signatures of the forwarding tables of 19 libraries with the real declarations in the NDK headers. The NDK compiler decides, one line per function: pointer, float, and integer width and signedness must agree. Of an enum only the width counts, because the platform data behind the tables calls every enum unsigned, also one with negative values. Functions that the headers do not declare, or declare in a way that cannot be compared (overloaded, variadic, a structure by value), are compared with the platform's `api_arm64.json` instead. The tables were generated from that file, so this part finds an edited row but is not independent. 26 libc functions have no usable signature there; those of them that the headers do not settle either are compared with nothing. A known difference can be listed in `KNOWN`; there is none now. A new difference, or a listed one that changed or went away, fails. The report `signatures.tsv` has both answers for each row, and the job log ends with the three totals. Every compiled file also has eight wrong signatures that must be reported and three right ones that must not. This checks the tables, not a call, and changes no coverage count. `scripts/test_syscall_numbers.py` does the same for the system call numbers, against the tables of Linux v6.12.

Every measured key has an individual deliberate wrong-value check using the exact same comparator as the actual summary, including all new resolve/forward keys. The full CLI also must fail with exit 1 for a representative in each category. Missing raw evidence, a failed shard, or an unexplained unknown key remains red.

中文：上游三套件取同次 CI 打过补丁的原始测试源和相同 AOSP gtest，独立 NDK 构建，不改组件。JNI 原断言逐项记录期望/实际；APK 和动态程序逐 GTest 用例核实际 XML、运行名及结果，缺项、跳过、超时照实判失败。库转发先对 libc/libm/libandroid 全部广告符号逐个实测解析（2,104 项），再用真实注册的通用 trampoline 和记录实参/返回值的假宿主逐函数核两个向量（477 项）。期望值按同一张注册表里的签名算，表里签名抄错要靠 `upstream/signatures.py`：用 NDK 头文件里的真实声明编译期核对，头文件没有的才比平台 json（表就是由它生成的，不算独立依据）；选中的函数没有 double，也没有栈上参数。这里只测标准标量/指针 marshalling；真实库副作用、回调、可变参数、结构体和自定义/链式覆盖仍未计为已测。所有工作在 CI，一项失败不掩盖其它独立项。

## Mock ABI extension and regression recording (batch 4)

The pinned stock libc, libm and libandroid selected tables contain no normal scalar signatures with double or more than eight integer or floating arguments. Four explicitly synthetic `mock:abi:` scenarios therefore use the real GetTrampolineFunc template with fake host targets: mixed double/float/register input and a double result; >8 integer/pointer arguments; >8 float/double arguments; and both exhausted banks followed by interleaved byte, short, boolean, int, float, double and pointer stack arguments. AAPCS64 slot placement is computed independently (x0–x7 and v0–v7; successive eight-byte stack slots for these scalar types, SP aligned to 16). The inputs include negative and nonzero distinct values, zero/null values, and poisoned unused high bits. Each original argument, host call count and raw return are compared, independently, for both vectors. The four generic cases do not credit any new library function or actual side effect. They are named device-independent scenarios in the source-derived denominator; all measured keys still require raw receipts and negative controls.

第 4 批：`adb root` 和 `adb unroot` 都只在正常重启导致的短暂断连时有界重试，核对最终 UID 0/2000，保留每次回执。之前已测但确实不稳或发现夹具空过时，把该项从 checked 移回待测并追加 `returned.tsv`（条目、原因、对应 CI 链接）；历史不可删改，新增记录必须与 main 的真实变化一致。此记录不免除仍在执行的测试、不降低健康门或覆盖分母。汇总区分仅符号解析、假宿主 ABI、上游测试、应用场景和开机/程序；另列退回数。新增四个合成 ABI 场景，双精度、整数寄存器耗尽、浮点寄存器耗尽、两者耗尽后混合窄参数走栈，实际记录并核对完整传参和返回值。只验证公开的普通标量 ABI，不声称新增库函数已通过。

## Source-backed mock extensions and explicit deferrals (batch 5)

The live mock and first-three-library resolver catalogs are each partitioned
into an active selected list and a reasoned deferral list
(`mock/deferred.tsv`, `upstream/resolve-deferred.tsv`). To return a formerly
checked forward or resolver key, remove it from its selected list, move it
from checked to pending, and copy the exact key, reason and failing CI URL
from the new append-only `returned.tsv` event into that class's deferral
file. Keep its source-derived denominator entry (including any explicitly
named scenario). CI checks the disjoint union against the actual source and
the checked/pending registries; missing, invented, duplicate, still-selected,
or unreasoned deferrals fail. For rechecking, remove the deferral only once
the original values are again required and checked; retain journal history.
Neither deferral list has an active entry in this batch.

The `mock-abi` count proves the ordinary C++ marshalling function, **not**
the generated direct call. Patches 0052 and 0058 add a separate generated
void-return path for suitable 4/8-byte integer-class signatures with at most
eight guest arguments. For the existing normal scalar mock stock catalog,
the exact same-signature, same-library source groups contain **118** names:
libc 6, libm 0, libandroid 112. Each receives its own
`mock:direct:<library>:<name>` case. CI uses the real typed binding,
checks its argument width mask and shared same-signature marshaller, and
executes the real `GenDirectVoidTrampolineAdaptor` with that case's
in-process fake scalar target. Both vectors compare every host argument,
call count, unchanged guest argument registers and return PC. These are
independently reported as `direct-adaptor`, separate from 481 C++
`mock-abi` cases. No actual platform/library operation is performed.
The source groups are candidates, not an assertion that the runtime
ProxyLibraryBuilder selected a particular real dlsym target, nor a check of
dynamic proc-address routes, Vulkan-specific handle arrays, or other
libraries. Those distinct cases are not credited here.

The five registered libandroid `ANativeActivity_*` wrappers use the real
`Guest_ANativeActivity` type and exact original `GuestArgumentInfo`
specialization and wrapper bodies selected from the patched source tree.
The test-only fake named targets use the verified public API types,
including signed format versus unsigned flags. Two valid guest structure
fixtures have different synthetic host handles and an independent instance
field; the recorder checks actual host pointer selection, call count and
each scalar argument. `custom-activity` counts these separately. They do
not exercise a real activity lifecycle or service; other handwritten,
callback and structure cases remain pending.

第 5 批：mock/resolve 暂缓名单必须与 returned.tsv 的真实退回记录逐项一致，
源目录的分母不缩减；未填理由、仍在选中名单、编造或重复记录均失败。
原普通 mock 中满足同库同签名的 direct-adaptor 候选是 libc 6、libm 0、
libandroid 112，共 118 个；按实际绑定和生成适配器分别测两个输入的实参、
次数、原寄存器及返回 PC，与 C++ 封送计数分开。不是实际库函数的业务验收。
五条 ANativeActivity 包装用源码原函数和真实 guest 结构，核映射后的 host
指针与各个参数；callback 等尚未覆盖，不把未测当通过。

### Bounded extra system_server name observation (batch 5 revision)

[Checks 52360131239, upstream-jni](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52360131239/job/161967055047) failed during the SDK remount boot's terminal snapshot, before the final planned bridge reboot. The earlier and primary system_server identities were still present with start count 1. One extra PPID-1 same-name process appeared only in that terminal process listing. The raw log buffers did not establish its fork origin or subsequent disappearance; that failed run remains failed.

The unique main system_server must have the current primary zygote as parent. Capture its actual kernel process starttime (the clock-tick field 22 of its ordinary /proc stat) as well as PID, parent, boot ID and the existing zygote64 and SurfaceFlinger identities. A PID reuse with a changed starttime, missing main, two zygote-owned candidates, unknown zygote child or changed primary is an immediate failure. For extra same-name rows outside the one zygote-owned system_server only, retain their full PID/PPID/name/args and take up to three further snapshots at one-second intervals. All primary identities and the starttime must agree across the observations and with the accepted boot; all extra same-name candidates must be absent in the final snapshot. Persistence, changed identity, unreadable starttime or missing/tampered evidence is red. Do not retry a case, wait for a replacement main process, or loosen any crash-buffer, start-count, feature, extension, bridge or value check. Raw process, zygote log, clock/boot ID and system_server stat fields through starttime are retained for each observation, including between endpoint captures, and replayed independently in the summary. A failed terminal snapshot is never replaced by a later clean one.

第5批修订：2026-12-28 的 upstream-jni 第1次重启末端出现额外同名 system_server，旧附件仅有这一次记录，未证明派生者或之后消失，旧轮仍失败。严格认当前 zygote64 下唯一主 system_server，PID、实际内核启动时刻（stat 第22字段）、其他主进程/boot ID 前后不变。只对非主同名项隔约一秒复拍最多三次，必须完全不再出现才过；主进程改变、额外仍在、两个主候选或证据缺失一律红。原始首次和复拍记录、案例之间观察都留存并独立回放，不重试测试，不降低原健康门或数值判据。

## Broader ordinary forwarding and real Builder route (batch 7, first library group)

The previous exact hosted run used 604 host mock cases: the component job
took 32m36s, the large Soong build invocation took 11m18s, and the isolated
host mock loop just 13s. Expanding all 2,920 remaining scalar and 1,493
direct source candidates in a single large C++ unit is not a reasonable
compile-time plan. This PR selects the following 13 smaller library tables
(including two verified zero-normal-candidate tables); large EGL/GLES/Vulkan
tables were held for the subsequent graphics group below. The CI generator
reads the actual already-prepared source tree, checks *every* selected
candidate against that tree and splits ordinary/direct sources in sorted
chunks of at most 64 cases per translation unit. No test-generated target
enters the shipping build. The bounded first group adds 802 per-symbol
cases (716 C++ marshalling plus 86 generated void adaptors), plus nine
synthetic real Builder route cases. The exact #65 hosted run
52402730012 completed successfully: component wall-time 25m02s, Soong main
build 7m09s, all 1,415/1,415 scalar forwarding/mock values and all-checks
passed. Execution of the fixture loop is a separate job and remains isolated
per test. The next group is split further if a job exceeds 40 minutes.

| Library | Ordinary scalar candidates | Shared typed direct candidates |
|---|---:|---:|
| libOpenMAXAL | 2 | 0 |
| libOpenSLES | 2 | 0 |
| libaaudio | 83 | 19 |
| libamidi | 13 | 2 |
| libandroid_runtime | 0 | 0 |
| libbinder_ndk | 168 | 30 |
| libcamera2ndk | 57 | 8 |
| libjnigraphics | 31 | 2 |
| libmediandk | 205 | 11 |
| libnativehelper | 12 | 2 |
| libnativewindow | 68 | 5 |
| libneuralnetworks | 75 | 7 |
| libwebviewchromium_plat_support | 0 | 0 |
| Total | 716 | 86 |

Only the actual registered normal scalar/pointer signatures with a default
host lookup and no chained override enter the per-function mock catalog.
Every new ordinary forward receives two independent arguments/return
vectors and the same genuine per-case raw receipt and negative comparator
as the first three libraries. The 86 per-name direct-emitter cases use the
same real typed binding and generated adaptor procedure; their direct
argument-count distribution is 3 with zero, 53 with one, 22 with two, 2
with three, and 6 with four. The existing per-function mock keys are
unchanged. None of these fake targets invokes actual graphics, media, JNI,
binder, allocator, thread, or platform-service operations. Resolving a
symbol, interface dispatch, real callbacks, extra/explicit/custom
registrations or the pointee's full structure contents are not thereby
measured. Both registered ANativeWindow_lock chained overrides are excluded from this generic list; the dedicated actual buffer fixture follows below.

**Actual Builder selection, separate from emitter-only tests.** The
test-only ordinary target DSO exports simple scalar functions and argument
recorders. The host test calls the real ProxyLibraryBuilder::Build and
InterceptSymbol from the source-backed runtime, looks up the resulting
ordinary wrapped entry through the existing TranslationCache test API and
executes that exact wrapper with owned synthetic scalar inputs. Each test
binding carries the real typed direct ABI specification and an observable
ordinary C++ marshaller which delegates to the original typed marshaller.
The observation distinguishes actual generated-direct dispatch (marshaller
count zero, real target called) from actual ordinary dispatch (marshaller
count and tag recorded, target called). Nine independently named
`mock:builder:` cases check two same-signature shared targets, same-width
different typed marshaller, unique signature, explicit target, floating
argument fallback, chained override precedence, separate single-row Builder,
and absent DSO symbol fallback. The last case observes the actual ordinary
missing-placeholder route without calling a nonreturning stub. Compare the
fixture DSO load count, target count/id/all arguments, ordinary marshaller
count/tag, override count, missing count and return PC for both vectors.
The ordinary Linux glibc test loader requires LAZY or NOW; a test-only host
linker wrapper adapts only this fake library's ordinary dlopen request if
that mode is missing, never any other library, and leaves real dlsym and
Builder selection untouched. No private builder state, test-only selection
algorithm, product source change or real application target is used.
Report these as distinct `builder-route` scenarios, not claims about real
exported library symbol dispatch. CI also checks its source-module scoping,
chunk completeness and separate raw receipt/negative control.

第7批第一组：按表启用13个较小库的实际普通标量/指针主表候选716条、
同签名生成直接调用86条，逐名双向量，按最多64例/C++编译单元分片；
另9个真实 Builder 选择场景逐符号核。实际运行 Builder+InterceptSymbol
和安装后的测试包装，借无真实业务作用的本地测试 DSO 的可观测封送函数
和目标回执区别直接/普通路，包括不同签名、显式目标、浮点、覆盖、
独立单表和目标缺失；不读私有状态、不重算规则冒充结果。
各测试均为 CI 夹具；大图形库和两个 ANativeWindow_lock 链式、七个回调的独立夹具见以下各节，均须完整 CI 值回执。#65 精确 CI 实测 component 25m02s、1,415/1,415 条通过、all-checks 全绿并已合；新增修订另等实测。

### Batch 7: independent custom callback and window-chain host receipts

The custom-forwarding fixture runs separately from the scalar-forwarding
fixture within the same hosted job; a scalar failure does not hide the custom
results. It copies the seven named libandroid handwritten callback wrappers
and their original looper helper from that CI build's prepared source. The
registered outer signatures and callback pointee signatures must match the
public ARM64 API declarations. Fake in-process host targets record exact
outer arguments, the real guest function wrapper invokes an ordinary guest
recorder on its own cookie, and the fixture compares every argument, callback
count and applicable callback/outer return. Frame and storage callbacks use
two independent valid input/cookie tuples; looper/input/sensor also test the
permitted absent callback. There are no system-service, file-mount, real
graphics or third-party calls in these mocks.

The two `ANativeWindow_lock` keys use their actual independent override-table
entries and primary registered marshals, copying the original chain and
stride helper bodies from the prepared source. Valid synthetic typed buffers
and rectangle/window objects, the fake primary return and fields, and a
test-local lookup of typed allocator functions exercise nine scenarios per
library: packed RGB, existing nonzero stride, actual YV12 row stride, Y16
byte/pixel conversion, Y8 describe fallback, allocation rejection, semiplanar
fallback, primary failure and matching-window cache reuse. Each compares
the original host lock arguments, return, every buffer field, allocation
description, allocator call counts and the resulting stride. This is not a
real gralloc/window service measurement.

The nine existing keys move from pending to selected only with complete
exact-value receipts, 35 vectors across the two fixture families. The
independent artifact manifest, raw logs, statuses and full summary
classify `custom-callback` and `custom-window-lock` separately. Every
measured key receives the existing all-key negative control, plus each custom
family's full CLI negative control. No new source dependence on patch
filenames or the patches directory. Other custom/aggregate/dynamic paths
remain pending until dedicated value fixtures actually pass.


The integrated plan combines the library group and the separate nine custom keys: required=16223, declared checked=3653, pending=12570. These are exact set-union/partition counts, not measured success until the corresponding full CI has passed.

## Remaining ordinary graphics forwarding tables (stacked batch 7)

This integrated batch was merged as #69 at ec0ac2df after the exact hosted
run [52415612309](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52415612309)
passed, including all-checks. It includes the earlier #65 and #68 groups;
the earlier #68 standalone run remains only diagnostic evidence.

| Library | Ordinary scalar/pointer | Same-signature generated direct |
|---|---:|---:|
| libEGL | 108 | 11 |
| libvulkan | 135 | 61 |
| libGLESv1_CM | 277 | 203 |
| libGLESv2 | 842 | 566 |
| libGLESv3 | 842 | 566 |
| Total | 2,204 | 1,407 |

These are all the previously inventoried ordinary normal candidates in the
five remaining libraries, from the exact per-name registered scalar
expressions in their prepared source tables. Chained overrides, explicit
targets, handwritten wrappers, dynamic proc-address routes, JNI, callback
pointers and aggregates do not become measured with this change.

The prior #65 component actually completed in 25m02s (Soong build 7m09s,
1,415 selected tests, scalar loop 44s). To bound compile growth without
duplicating giant test bodies, graphics cases are sorted/grouped by the
exact library, typed parameters/return, kind, registered expression and
direct peer expression. Within each bounded 64-case translation unit,
identical signatures share the same ordinary typed fake-target/test body.
The noinline body uses exactly the previous two-vector argument/return,
register/stack placement and direct-adaptor oracle; there is still a
distinct named GTest invocation and distinct expected/actual raw pair per
symbol in its own host process. The actual #69 run reported 2,204 named ordinary graphics cases with 636
shared bodies, and 1,407 named direct cases with 190 shared bodies, in a
total of 56 guest ABI and 26 direct-adaptor test translation units.
Component wall-time was 33m13s, including its 12m30s main Soong invocation.
All 5,029/5,029 scalar forwarding/mock and 9/9 independent custom entries
passed. The summary measured 7,267 of 17,633 keys, with 10,366 pending.
These are measured results for that exact head, not an estimate for
future additions.

Registry transition from the exact stacked parents: 2,204 known pending
ordinary keys moved to the selected plan, 1,407 separately named direct
scenarios added. Exact named counts are selected scalar/direct/activity/
builder 5,029 (including three additional review Builder scenarios),
combined declared checked 7,267, pending 10,366, denominator 17,633,
scenario keys 1,649. Nine separate window/callback keys remain
included. No function is measured merely because it shares another
function's signature, or because it resolves; the raw receipt parser and
summary still require both actual vectors for every name (5,029 scalar
runner cases), every negative control and all earlier gates.

Only the actual prepared source registration supplies each selected
expression. No product, device library, graphics service or real external
application is modified or called by these ordinary ABI fake-target tests.
The remaining non-scalar/custom/dynamic and actual graphics operation
semantics are still unmeasured.

### Review correction after #65 (new cases require fresh CI)

The actual #65 run [52402730012](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52402730012) completed successfully, including all-checks, component 25m02s, and 1,415/1,415 scalar forwarding/mock values. The #65 first group is measured; the changes below were measured separately by the successful exact #69 run above.

The original single float signature could not distinguish a disabled direct binding from the lack of a typed peer. A second same-signature float target now shares its exact marshaller; two matching non-void targets likewise share their typed marshaller. Each must select the real ordinary Builder branch despite the available same-signature peer. The pair with an actual uint64_t return also compares the final guest x0 value to an independent constant derived from the two input vectors. This adds three named Builder cases (12 total; the existing nine unchanged in scope). Receipt shape is 10 words for the existing/float cases, 11 for the two non-void returns. The new signed-int64 vectors contain meaningful high words and have the opposite low-32 sign, so a truncated sign-extended value cannot agree. The seven actual callback wrappers now poison only their declared 32-bit integer input slots' upper words, never pointer or long fields. No product behavior or gate is loosened.

## Batch 8: normal Vulkan direct routes and isolated host compile

The exact ModAVD/ModAVDDigitalis#71 run [52431066407](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52431066407) is the measured baseline for this split. Batch 8 separates the
Android forwarding-specific generated host fixture from the distribution
component job. Both hosted jobs fetch the same pinned source and apply the
same product changes. The test job derives a private host-only sibling of
the pinned packaging build entry point, checking the exact target block and
build invocations before selecting the existing ARM64 host test target. The
distribution job no longer generates Android test-only sources and keeps its
original shipping bundle, host tests, Linux runner, and component
file check. The Android forwarding runner compares the two
source-pin receipts and verifies the host fixture archive's hashes before
executing either independent fixture. The new compile job is a required
dependency of both forwarding and all-checks. The exact accepted run passed
all-checks (242 successful jobs, two conditional signal-stress skips);
its 74-entry built SHA256SUMS receipt is byte-identical to the committed
hash list. The component wall time was 25m43s instead of 33m13s, and the
separate forwarding host compile job took 17m48s. Soong main invocations
took 8m35s and 7m58s, respectively. The actual generated graphics catalog
contained 2,205 ordinary names / 639 shared bodies and 1,429 void direct
names / 212 shared bodies, plus 37 distinct return32 entries.

The previous 61 named Vulkan void direct cases were only the shared
same-signature subset. The normal Vulkan registration table's typed
integer/pointer bindings and library-specific Builder selection yield 83
void direct candidates (22 previously omitted singleton signatures) and
37 ordinary 32-bit result candidates, independently derived from source.
The latter have a separate actual direct-return adaptor and a separate
`direct-return32` reporting category. The compile-time typed metadata
comparison covers every normal Vulkan scalar row, including excluded
signatures. The old ordinary C++ mock coverage is retained; this does not
credit it as the actual normal Vulkan direct route.

Each candidate has its own process and two independent expected/actual
vectors, recording argument width metadata, every argument, exact host
call count, unchanged guest general registers (other than the applicable
result register), stack pointer and return PC. The return32 cases compare
the complete guest x0 word to the expected zero-extended 32-bit value,
including a result with its low-word sign bit set. Four additional actual
Builder cases use a single registered fake target in otherwise identical
Vulkan and non-Vulkan library tables (void and 32-bit result); the observed
ordinary marshaller count/tag, call and result distinguish the actual
library-specific selection. The local host test DSO is scoped only to
these ordinary tests; no real graphics operations are called.

Signed 16-bit scalar arguments are included in the actual catalog, adding
the previously pending `forward:libGLESv1_CM:glDrawTexsOES` ordinary case.
The exact accepted run measured all 5,093/5,093 scalar mock selections and
9/9 independent custom cases with matching values. Required=17,696,
value-checked=7,331, pending=10,365, scenarios=1,712; existing coverage and
negative controls passed. The focused raw receipt review included all 83
normal Vulkan void, 37 return32, four library-specific Builder and one
signed-16 case (125 keys, 250 vectors, 2,522 words, all matching).
Dynamic proc-address, specialized array paths, other handwritten
callbacks/aggregates and actual graphics operations were deliberately not
part of that measured batch.

## Batch 8 follow-up: ordinary dynamic graphics procedures

The ordinary dynamic route is measured separately from ordinary exported
forward and direct-emitter cases. This fixture uses the actual prepared
upstream EGL primary wrapper and actual Digitalis ANGLE chain, plus the
actual prepared Vulkan primary lookup wrappers and the generated ARM64
procedure table. Only the test-only source copy excludes the shipping
export registration; the original lookup and marshalling bodies, typed
registrations and selected generated functions are retained.

The 21 already-inventoried names (42 vectors) include three outer
procedure queries and 18 returned ordinary procedures. The local fake
lookup records the complete query name and applicable handle, exact
count, returned function identity, actual registered wrapper invocation
and return PC. The fake function records all input values and applicable
outputs/results. EGL includes normal integer and float calls and an
actual ANGLE extra table entry. Vulkan includes handle and offset arrays,
ordinary submit/submit2, barrier/barrier2 and descriptor write/copy
arrays, including core/KHR names. Public LP64 input sizes and field
offsets are independently compared with the guest layout, with valid
owned handles and typed objects only. Small valid arrays and five-element
ordinary arrays must agree with the exact field/element values; the
selected borrow-path cases also compare the expected reuse observation.
The three small descriptor payload kinds are image, buffer and texel.
No external graphics driver or actual graphics operation is invoked.

The isolated host compile includes the real generated Vulkan definitions;
the exact third-revision hosted run compiled and linked the fixture and
measured every selected dynamic value. The strengthened field-value
checks below still require their own hosted results and full acceptance. Every case emits an exact
separate receipt including actual length, two required vectors, success
identity and independent expected/actual values. Results are classified
as `dynamic-procedure`; the earlier scalar and handwritten test groups
and all-key negative comparisons remain mandatory. Required=17,696,
declared checked=7,380, pending=10,316; these are registry counts only.
The second vector now uses distinct nonzero fields for ordinary submit
flags, semaphore device indices, command device masks, dependency flags,
descriptor binding and array indices. Conversion of actual pNext chains
is still untested; these cases use null pNext. Other procedure names,
handwritten callbacks, structures and variadics remain pending.

## Batch 8 follow-up: remaining ordinary callbacks and aggregate return

This integrated test-only follow-up from ModAVD/ModAVDDigitalis#71 selects 28 previously pending
ordinary named registrations, each with two independent valid local value
vectors. Actual normal typed callbacks are taken from the prepared source
registration and checked against public ARM64 function/callback argument
and result types: AAudio (5), MediaNDK (5), Camera (1), BinderNDK (8).
The actual registered typed trampoline calls a process-local fake host
function, which calls the actual wrapped guest callback with owned
synthetic context and ordinary arguments. The guest recorder observes
each supplied scalar or opaque pointer, exact invocation count, and
applicable return. Neither real Binder connections nor platform services,
media devices or real applications are used. Opaque pointer bit transport
is not a claim about their real pointee semantics.

The separate handwritten fixture uses the six actual MediaNDK wrappers:
image and buffer listeners, async codec callback (the four-function
AAPCS64 structure by value), and data-source close/size/read callbacks.
Two actual Camera availability register/unregister thunks use their
original typed helper and compare callback argument/cookie/return values
and registration/unregistration callback identity. The actual
native_bridge_mallinfo wrapper returns all ten distinct bionic unsigned
64-bit fields into the valid AAPCS64 indirect-return buffer. The public
source metadata verifies the 80-byte structure and exact offsets.

NeuralNetworks has no normal registered callback in the selected source
tables. Variadic declarations were independently inventoried in all 21 source
libraries: 48 public declarations (39 libc, 9 libandroid_runtime), the latter
nine primary entries are non-callable stubs, and there are no callable
variadic primary registrations. No exported declaration or stub is
credited as executed; the CI preparation retains the actual inventory. Other camera capture/extended structures, complex
parcel/allocator callbacks and special typed paths remain pending.

The independent host artifact has per-case raw expected/actual receipts,
exact vector length, success record and statuses. The coverage summary
classifies `ordinary-callback` and `aggregate-return` separately and
retains the old scalar/custom tests and every negative control. Each
ordinary guest recorder now writes its own function identity; the
independent expected identity is assigned by the callback role. Camera
swap and duplicate-target negative controls must both show the precise
identity-only mismatch using the real wrapper and fake local host.
Signed 32-bit callback arguments include negative values and unsigned
arguments include high-bit values. The third-revision raw receipts
measured all 28 entries (56 vectors); the strengthened fourth revision
must be measured anew. Required=17,696 / declared checked=7,380 /
pending=10,316 remains the registry; the full gate remains mandatory.

## Integrated follow-up measured baseline

Both follow-ups share the exact accepted shipping baseline and independent
host compile. Their 21 dynamic and 28 ordinary callback/aggregate keys
are disjoint additions from the prior pending list: 7,331 + 21 + 28 =
7,380 registered checked, 10,365 - 21 - 28 = 10,316 pending; denominator
17,696 unchanged. The original 5,093 scalar mock and 9 custom entries
remain mandatory. Both additional runners retain separate complete raw
receipts and run even if an earlier value group failed after fixture
verification.

The exact third-revision head 5903d3d566976ead83e89632dc9f7ad18d5834cb,
[run 52455157812](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52455157812),
measured 16m36s for host compile and 32m38s for the component job.
The [forwarding job](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52455157812/job/162291288606)
reported 5,093/5,093 scalar mock, 9/9 custom, 21/21 dynamic (42/42
vectors) and 28/28 remaining (56/56 vectors); these exact earlier raw
measurements do not establish the strengthened fourth-revision checks
or whole-run acceptance. Shipping build and pinned SHA gate are
unchanged. No local compilation or testing is performed.


## Batch 9 ordinary value measurement and ANGLE usage fix (C9)

This measures previously pending named JNI operations and ordinary
EGL/GLES/Vulkan dynamic procedures. The original C9 base was
ModAVD/ModAVDDigitalis#72 (main ccad2d0f), then complete-source main
8e8d19db (#64, including #75/#77/#78), now main 8db2eb6e (#70).
All 3,909 C9 candidates now matched in corrected-head hosted run
52518990922, head 414d8a18. The two remaining measured ANGLE keys are
registered by #93 rather than this C10 change. The registration is based
on actual exact receipts, not on the declaration or code change alone.

The first complete four-group hosted measurement was run 52510545478,
head b9faf858: all groups compiled; 3,907 of 3,909 candidates matched
both exact vectors (JNI 234/234, EGL0 1,720/1,722, EGL1 1,722/1,722,
Vulkan 231/231), zero actual null/unsupported lookups and all 16 actual
negative controls failed as intended. Only the two pixel-local-storage
ANGLE functions had value differences, both at the trailing usage
argument. The two ordinary GLbitfield forwarding signatures are now
corrected. Corrected head 414d8a18 repeated all 3,909 exact raw comparisons
for the registrations to pass; unsupported/missing or mismatching
receipts cannot make the retest pass. Detailed measured evidence and
static catalogue comparison are in mock/PENDING-ABI.md.

* The JNI catalogue has 229 JNIEnv slots plus all five JavaVM slots.
  Its ordered signatures agree with the Android17 public JNI header
  (the 31 A-form jvalue pointers are const-qualified in that header).
  Every fake target has its own identity and a typed signature and
  independent slot-offset assertion. The actual original product
  jni_trampolines.cc and generated headers (not a second implementation)
  wrap the two owned fake JNIEnv objects and one owned fake JavaVM.
  Two independent ordinary vectors call each wrapped slot from the guest
  ABI frame, recording argument values, actual target identity, host
  receiver, return bits, applicable out values and return PC. Ordinary
  method calls include A, V and direct variadic variants, public AAPCS64
  GP and FP stack spills, default float promotion, and signed/narrow
  values. RegisterNatives records its actual method record and uses the
  real guest-JNI callback wrapper to enter a self-contained ARM64
  function, checking owned output words and its return. Field/array/
  reference/string, two-way environment/VM mapping and other ordinary
  entries are included. The JVM and all method data are process-local
  test stand-ins; no real Java class loading, abort, service or platform
  policy is exercised. Existing real Android JNI scenarios are preserved.
* The dynamic catalog covers all 4,202 previously pending proc names. It
  records independent public Khronos/ANGLE/Android registry declarations
  and separates ordinary scalar/handle/address ABI candidates from
  structure, callback, pNext and platform-specific forms. The ordinary
  candidates (3,444 EGL/GLES and 231 Vulkan) genuinely call the prepared
  eglGetProcAddress (including its actual ANGLE chain) or the device/
  instance Vulkan lookup wrapper. The fake host records exact requested
  name, applicable handle, expected address, each target's unique ID,
  every public typed argument, result and returned PC. Only an actual
  kHostWrapped cache entry is invoked. All buffers and handles are
  bounded owned local test stand-ins; pointer ABI transport does not
  demonstrate actual pointee semantics or a real graphics operation.
  A genuine null from the registered lookup is reported separately as
  unsupported, not an observed successful value. The actual lookup
  route and original source registrations remain checkable.
* There are four parallel independent hosted host-only compile groups:
  JNI (234 entries), EGL 0/1 (1,722 each) and Vulkan (231). Name-specific
  fake targets delegate to shared bodies for the same public signature;
  each raw result is isolated, and each group retains its own compile
  and execution logs. All four run only after the existing approval
  gate. Source pins and packed binary SHA are independently compared
  with the shipping component. Actual wrong-slot/identity, missing or
  extra argument and width controls must produce their exact intended
  mismatch; the raw parser also independently rejects missing or extra
  vectors. Candidate summary re-parses every group; one group's failure
  does not erase the others. All new jobs are covered by all-checks.
  Build times will be reported from CI; subdivide again if a group
  exceeds the 25-minute compile target. No Windows-local build or test.

* Product source provenance: the repository paths are
  `src/binary_translation/` and `src/native_bridge_support/`.
  The composite build action runs `scripts/component.py apply` before
  C9 generation, installing these checkout trees into the pinned AOSP
  build directories; both generators read those installed sources.
  The scripts quick check verifies the JNI declaration and ordinary
  graphics registrations directly against the checked-out source trees,
  and checks that the install precedes C9 fixture generation. The
  separate binary receipt hashes and existing independent value
  checks are retained. The repository component file list is
  `component-files.txt`; the generated binary archive retains its
  internal SHA256SUMS receipt.

The first complete candidate run observed all 3,909 keys / 7,818
vectors; exactly 3,907 matched and two did not. Corrected C9 head
414d8a18 subsequently measured all 3,909 equal on run 52518990922.
The last two ANGLE keys are registered by #93, not C10; the strict
independent C9 summary and verify_raw still require fresh exact hosted
receipts. Refer to mock/PENDING-ABI.md for still-pending forms.


### C9 pre-measurement review: independent argument slots

Ordinary unbounded scalar slots now always use the full-width independent
value oracle indexed by the exact slot, never a modulo counter. The
second vector supplies negative signed 8/16/32/64 values, unsigned 8/16/32
high bits, and nonzero high and low 32-bit halves for 64-bit values.
Public ordinary Vulkan enum arguments use distinct representable integer
values in a separate range (not real driver commands). The runtime
fixture rejects any duplicate expected argument word before invocation.
There are at most 17 arguments in this catalogue, no actual C++ bool
argument, so even 8-bit values suffice. GLboolean/EGLBoolean/VkBool32
and enum returns keep their ordinary two alternatives; all other
integer returns use the full-width values, including GLushort
glGetStageIndexNV with the second vector's high bit set.

The only constraints are the explicitly named 42 Vulkan length-bearing
signatures in c9_procs.py's BOUNDED table and three ordinary
glGetPointerv aliases. Public registry len/altlen associates these array
or byte-size slots with the owned data. The actual generated Vulkan
HostArrayHolder path uses Length() for a non-compatible array; the
manually handled vkFreeCommandBuffers also has a conditional count
loop. Preserve legal counts/sizes even when a compatible LP64 array is
borrowed in place. Each cell has 256 bytes and up to 32 initialized
typed elements; the associated counts, byte lengths and relevant
stride/count combinations remain inside that cell. Other scalar slots
of these names still have the full-width values. The ordinary GL
pointer-query pnames stay on non-callback pointer queries.

In addition to the prior 13 controls, each of the three dynamic groups
now has a true same-type integer argument-swap control. The real guest
frame swaps glColor4i slots 0/3, glUniform4i slots 1/4, and
vkCmdDrawIndexed slots 2/5 before invoking the actual wrapper. The
independent expected list and fake receiver's own recording remain
unchanged. Both vectors must fail exactly at the two swapped positions;
the parser rejects any other change, equal operands or false success.
The old JNI Count(2 + index + vector) was audited: it is injective within
one call; no JNI change is needed. The candidate ledger and all actual
lookup/host identity, result, raw receipt and CI gates remain unchanged.


## Android program, app and callback cases (D12)

These cases run in the jobs that were there before. Each one has to give its
expected value or have a registered known error, so a wrong value fails its job.
All 151 forwarding and JNI entries and all of the guest cases are in
`checked.txt`: they had their expected values in run
[52621461148](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52621461148),
three camera registrations only in [52638379785](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52638379785),
after the product was corrected, five later guest cases in
[52676873004](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52676873004)
and `D12.AbortHandler` in
[52742310348](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52742310348).
The summary computes them again from the raw output of every run, and a missing
or different one fails it.

A guest case is an item under the name of its case, `d12:app:*`,
`d12:program:*` or `d12:ndk:*` (`d12_receipts.py`); only the EGL frame has an
older name, `gfx:gles-readback`. That makes 58 more device scenarios. 25 libc
functions that had no case of their own stand on the `d12:ndk:D12.*` cases, see
`derived.tsv` for what each of them establishes. The changed-input controls are
no items. They must fail in their own way, or the shard fails.

* App shard: an offscreen EGL frame, an asset, a bitmap, a surface, shared
  memory, and a pipe whose read end belongs to a `ParcelFileDescriptor`. In the
  pipe case the guest closes Java's descriptor with a system call. That must
  return 0 and leave the descriptor open, because a host object owns it. The
  same call on a pipe of the guest must close it (`EBADF`).
* Program shard: `/proc/cpuinfo`, fdsan, `libc++.so` and `linker64`.
* `upstream-ndk` shard: the stock `file_test.cc` and `d12_bionic.cc`, one
  process per case. `File.Getdents` and `File.FdPrintf` have no public ARM64
  symbol and are not run. `__get_thread_stack_top` has none either, but the
  exported `android_unsafe_frame_pointer_chase` calls it: `D12.FrameWalk` lets it
  walk through three functions on the main thread and on another one, and compares
  the return addresses. The forward stands on this case, see `derived.tsv`.
  `D12.AbortHandler` calls `abort()` in a child whose own `SIGABRT` handler ends it
  with exit code 73, before the system would report a crash. Its control,
  `D12.AbortHandlerMutant`, ends the child with another code.
* Forwarding mocks: the remaining callbacks, the camera callback structures,
  OpenSL ES and OpenMAX AL. The C9 JNI group has the 33 functions that take a
  `JNIEnv` or an `ARect`.

The two extended camera availability registrations also check two fields that
the thunk leaves on its stack. The product's own conversion fills a structure
whose bytes are known beforehand, and the test copies the two fields as memory:
each must be the wrapper of the guest's callback, or empty when the guest has
none. It never calls them.
For `ACameraManager_openSharedCamera` the host must get the wrapper of the
guest's `onClientSharedAccessPriorityChanged`; see `fields` in
`d12-results.json`.
In the first run the two extended registrations left both fields unset, and the
shared callback did not reach the host. The corrected product passed all three.

`d12-known-wrong.json` holds the known errors of these cases, in the form of the
C10 file `mock/c10-known-wrong.json`. There is none now.
Add an entry only from a CI run: the key, the receipt that the failed job prints,
the reason and the link to the run. A case that then fails in another way, does
not fail any more or does not finish is an error. A known error stays in
`not-yet-tested.txt`. Negative controls cannot have an entry. `d12_known.py` lists
the receipts.

中文：D12 的用例都放在原有作业里，值不对就会让所在作业失败。转发、JNI 的 151 条和客体用例
都已登记为已测，每次运行都从原始输出重算，缺一条或不一致就失败。
客体用例用自己的名字（`d12:app:*`、`d12:program:*`、`d12:ndk:*`）作条目，读回像素沿用
`gfx:gles-readback`，场景因此多 58 条（其中 5 条后加的客体用例在运行 52676873004 量过后登记，`D12.AbortHandler` 在运行 52742310348 量过）；另有 25 个 libc 函数由 `d12:ndk:D12.*` 用例推出，见 `derived.tsv`，`__get_thread_stack_top` 靠的是 `D12.FrameWalk`。相机的两条扩展注册
和 `ACameraManager_openSharedCamera` 首轮量到产品错，修好后在运行 52638379785 量过。
`d12-known-wrong.json` 登记已知错，格式和 C10 的一样，现在是空的，只按 CI 实测
登记：现象变了、没了、修好了或没跑完，都算失败。登记过的仍留在待测名单。

### Forwards that only the Digitalis tables have

The upstream tables stop the program for 13 `jni*` functions of `libnativehelper`,
the 17 functions of `libwebviewchromium_plat_support` and two of `libbinder_ndk`.
The Digitalis tables provide them. `mock/extra_forwards.py` tests those 32 functions
and the WebView library's `JNI_OnLoad` in the C9 JNI group. Of the original 32,
31 had their expected values in run [52676873004](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52676873004)
and are in `checked.txt`. `jniThrowExceptionFmt` was wrong there, and right with the corrected
product in run [52686698420](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52686698420). Each case takes the row out
of the product's own table and gives it a local host function. The signatures come
from the AOSP headers and must match the platform's description of the ARM64 library.

* The functions with a `JNIEnv` get the host's environment. No result is compared
  where the library returns nothing.
* WebView's `JNI_OnLoad` receives the mapped host VM and the original reserved
  pointer exactly once. The two C9 calls return a JNI version and a negative error.
  With no mapping, a foreign VM or a missing host function, the trampoline must
  return `JNI_ERR` without calling the host. The mock does not start a real JVM.
* The three `Register` functions of the WebView support library: the environment
  comes from the host VM, once for a thread the VM knows and once for one that has to
  be attached and detached. If there is none, the host function must not run.
* `jniThrowExceptionFmt`: the library takes a `va_list`; the variadic form of the
  header is an inline function around it. The case compares what the app sees after the
  call: the pending exception with its class and text, and the result. An exception that
  was pending before is replaced. If the class is missing or the throw fails, the result
  is -1 and the exception of that failure stays pending. The library formats with
  `vsnprintf`. The product had a formatter of its own that knew no `%i`, `%X`, `%f`,
  precision or `%-5s` and dropped the rest of the text there, so each of them has a call.
  Now it converts the list and calls the library. Three calls have more arguments than
  registers, two of them from functions with fewer than two named arguments.
* `AServiceManager_registerForServiceNotifications` delivers one notification to a
  guest callback, and passes a missing callback on as missing.

Two controls must fail: another thread's `JNIEnv`, and a size with its two values
swapped. A wrong value of these cases can be listed in `d12-known-wrong.json`.

WebView 支持库的 `JNI_OnLoad` 是 C9 额外核对的第 33 个转发。每次只调用一次宿主函数，核对映射后的宿主虚拟机、原样传入的保留参数、返回的版本号和负错误码。没有映射、传入其他虚拟机或找不到宿主入口时，必须返回 `JNI_ERR` 且不调宿主。这里用模拟的虚拟机。

上游表里直接终止程序、由 Digitalis 表补上的 32 个转发包括 `libnativehelper` 的 `jni*` 13 个、
WebView 支持库 17 个、`libbinder_ndk` 2 个。用例取产品自己表里的那一行，换上本地的宿主函数，并进 C9 的
JNI 组。31 个在运行 52676873004 和期望一致；`jniThrowExceptionFmt` 那次量到产品错，修好后在运行 52686698420 一致，32 个都已登记为已测。它按库的真实声明用 `va_list` 调，核应用看得见的结果：
挂着的异常是哪个类、什么文本，返回值是多少。真库用 `vsnprintf`；产品原来自己格式化，不认 `%i`、`%X`、`%f`、精度和
`%-5s`，遇到就把后面的文字丢掉，这几种各有一次调用。现在产品把参数列表转成宿主的格式再调真库；
另有三次调用的参数比寄存器多，其中两次来自只有一个或没有具名参数的函数。

`program:exec-argv0-distinct-executable-name` was right in the same run and is registered:
argv[0] names a second executable in the working directory, and the file that was started must
still be the one that runs.

### OpenSL ES and OpenMAX AL interface methods

`mock/itf_forwarding.py` covers the 229 interface methods that the D12 cases do
not: 167 of OpenSL ES and 62 of OpenMAX AL. They run in the forwarding mocks
job, one process per method. All of them had their expected values in run
[52676873004](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52676873004)
and are in `checked.txt`.

A fake host library hands out complete interface tables. ARM64 code calls the
create function, gets the interface from the product's own `GetInterface`
trampoline and calls the method through the table it was given. The product
files are compiled whole, so the trampolines are the ones that the product
installs, including the Digitalis overrides. A table with a method that got no
trampoline fails its cases.

* The list of methods comes from the registrations of the product. It has to be
  equal to the interface tables in the public headers, both when the fixture is
  generated and in the compiler. The types come from the headers alone.
* Every method runs with two sets of values. Each argument has a value of its
  own. Integers have the top bit set in one set and clear in the other, and the
  register bits above a narrow argument are the opposite of its sign, so a wrong
  position, a value that is not cut to its type and a wrong sign extension all
  differ.
* The host compares nothing. It records the method, the number of calls, all
  arguments and the memory behind each pointer, writes one object of the
  declared type through each pointer that is not const, and returns a value that
  belongs to the method. The bytes around every block must stay as they were.
* For the five callback registrations the host calls the callback it was given.
  An ARM64 function records the arguments, up to eight, and its return value has
  to arrive. The registration is then repeated with a null pointer, which must
  arrive as null.
* Nine controls change an input after the expected values are complete: a sign
  bit, the upper half of a value, two swapped arguments, an argument on the
  stack, another method, input memory, output memory, the result and a callback
  argument. Each has to be reported in exactly the planned words.

What this does not show: that Android's own library accepts the values, and the
layout of structures, which both sides share. Only the low 32 bits of a result
are compared, since the rest of `x0` is undefined. Known errors go into
`d12-known-wrong.json` under the rules above.

中文：`mock/itf_forwarding.py` 核 D12 没核的 229 个接口方法，OpenSL ES 167 个、OpenMAX AL 62 个，
在原有的转发作业里跑，每个方法一个进程，在运行 52676873004 全部和期望一致，已登记进 `checked.txt`。宿主放一个假库，
给出完整的接口表；ARM64 代码建对象，经产品自己的 `GetInterface` 取到接口，再从表里调用每个方法。
产品源文件整份编译，方法清单取自产品的登记，必须和公开头文件里的接口表一致，类型只取自头文件。
每个方法两组参数，各参数的值都不同，一组最高位是 1、一组是 0，窄参数上方的寄存器位填成和符号相反，
参数错位、没截断、符号扩展错都看得出来。宿主记下全部参数和指针指向的内存，写输出参数，返回指定值；
五个登记回调的方法还核回调的参数、返回值和传空指针。九个改过输入的反例必须正好在预定的位置报错。
没有核安卓自带的库是否接受这些值，也没有核结构体布局（两边共用）。

### C10: first ordinary typed graphics measurement

The per-key classification is `mock/c10-inventory.tsv`: all 664 pending
at the C9 starting head (518 Vulkan dynamic procedures, 127 Vulkan
forwarding entries, 11 EGL procedures, and four direct entries each
in GLESv2 and GLESv3). Each row identifies the actual direct registry
entry, dynamic lookup category and generated/handwritten or Digitalis
extra wrapper. There are 61 non-Android-platform/ABI rows (58 explicit
platform extensions and three Vulkan SC procedures). All 61 are in
`not-tested.tsv`. The two direct glGetVkProcAddrNV entries have no primary
wrapper. The product's stub for them returns null, which a unit test of the
component job checks (`derived.tsv`). The callback of the AMD debug
registration has six arguments, while the product table describes seven.
Its case calls it with the public signature. The two C9
ANGLE keys measured equal in the prior corrected-head CI and were
registered with C9.

This C10 cohort measures **599 entries** with **2,728 ordinary value
vectors**, including separate direct and proc routes. All of them are
registered, see the measurements below:

| Compile / receipt group | Keys | Planned vectors |
| --- | ---: | ---: |
| vkflat | 215 | 894 |
| vxearly | 162 | 824 |
| vxlate | 161 | 786 |
| vkspecial | 46 | 194 |
| glpair2 | 8 | 16 |
| glpair3 | 7 | 14 |
| Total | 599 | 2728 |

Twenty distinct original case groups keep their GTest/receipt names.
Six compilation groups share common test-only sources across those
groups (matrix max-parallel four); the two GLES local driver fakes
remain in different binaries. There are 215 flat/by-value structure
and bounded top-level array candidates, 323 nested-field and allocator
candidates, 17 separately typed callbacks, and 43 specialized descriptor,
geometry, ordinary local lifecycle, opaque mock-result, Android
base-structure or callback candidates. The local opaque result sizes are
mock contracts, not actual GPU capture-data sizes. There is no actual
driver, device, graphics service, external native resource or CUDA launch.

The exact public Vulkan registry and normal typed arguments determine
the value oracle; the Vulkan SC-only commands and types are not in the
Android fixtures. Android's public native-buffer declarations supply
the two gralloc types. The fixed two-element fragment combiner array
is passed and compared as an array, not a scalar. The extra Vulkan
table is compiled in a separate test-only translation unit. Its actual
row supplies the normal named extra wrapper; the ordinary primary
direct fixtures select the actual registry wrapper and call a local fake
target, not the shipping ProxyLibraryBuilder installation path. The
existing proxy-library builder tests cover installation separately.

Five more receipts, 16 vectors, belong to entries of this table and are
kept apart from their normal values, under the name `<entry>#<what>`
(`mock/c10_vk_unknown.cc` and `mock/c10_vk_ahb.cc`, group vkspecial):

- `#unknown-node`: a pNext chain with a structure type that no registry
  defines between two known ones. Vulkan lets newer extensions add such
  nodes, so the host has to see all three in the same order. For the
  unknown one only the type, the address and the successor are compared.
  `vkCreateBuffer` has a root the product rebuilds,
  `vkCmdBindDescriptorBuffersEXT` one that it forwards as it is.
- `#android-chain`: `VkImportAndroidHardwareBufferInfoANDROID` or
  `VkExternalFormatANDROID`, alone and next to known nodes, with the
  default allocator, on the direct `vkAllocateMemory`, `vkCreateImage` and
  `vkCreateSamplerYcbcrConversion`. These entries then hand the guest's own
  chain to the host, so the address of every node is compared as well. The
  buffer is an opaque token, never a real AHardwareBuffer.

An entry with such a receipt counts as tested only if its own values and
the extra receipt are both equal, also when they are measured in different
groups. A known error of the extra receipt keeps the entry pending.

First measurement, run
[52621461148](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52621461148),
head a4d1f16d, before any product fix: 592 of the 603 receipts were equal,
six had different values and five ended with SIGSEGV. The product was then
corrected, and all 603 receipts were equal in run
[52638379785](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52638379785).
`proc:egl:glDebugMessageCallbackAMD` was added later and was equal in run
[52676873004](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52676873004),
as were the other 603 receipts.
These 599 entries are in `checked.txt`. `coverage.py` computes them again from
the raw output and process exit of every run, so one that is missing or not
equal fails the summary. These 11 were wrong at first:

| Entry (`proc:vulkan:`) | First measurement |
| --- | --- |
| `vkBuildAccelerationStructuresKHR`, `vkCmdBuildAccelerationStructuresKHR`, `vkCmdBuildAccelerationStructuresIndirectKHR`, `vkGetAccelerationStructureBuildSizesKHR`, `vkGetDeviceFaultInfoEXT` | SIGSEGV |
| `vkCreatePipelineBinariesKHR`, `vkGetExternalComputeQueueDataNV`, `vkGetPipelineExecutableInternalRepresentationsKHR`, `vkGetQueueCheckpointDataNV`, `vkGetQueueCheckpointData2NV` | different values |
| `vkCreateBuffer` | its own values equal, `#unknown-node` different |

Nine genuine changed-input controls cover ordinary field and array
values, a shorter recognized public chain, allocator and debug callback
argument changes, an ordinary nested semaphore value, swapping two
ordinary blob callback registrations, a chain without its unknown node
and another imported buffer. Every candidate requires exact
raw values and terminal GTest exit status. Missing/unexecuted/null
lookup is not a value mismatch or a pass. Natural process termination
retains the independent exit signal and complete prefix vectors; each
test has its own process, stdout and exit receipt. Per-key isolation
preserves results even if another candidate cannot complete. Actual
controls require a changed host receipt rather than a guest-only
memory difference.

The reviewed ordinary known-wrong policy is
`mock/c10-known-wrong.json`; it starts with no entries. A later exact
measurement may be reviewed into the policy using the candidate key,
reason, actual CI evidence link and complete differing-word/length
receipt (or a naturally observed fault termination with its signal
and completed-vector prefix). Differing values are never masked. An
address is different in every process, so a differing one is written as
the first word with the same address: `expected[4]`, or `actual[9]` if it
is not expected at all. A failed check that the receipt does not show
makes the case an error, whether or not the rest matches.
An exact known-wrong match is reported separately, remains pending
and does not count as a successful value. New errors, changed
phenomena, repaired values, invalid receipts or missing execution
fail the gate. The summary rechecks raw values, process exits and
the policy digest independently; negative controls cannot be waived
by this policy. The job page of the summary lists every case that is not
equal: its signal and the number of vectors before it, or the words that
differ. The complete receipts are in the job log and the artifacts.

The independently reduced Android17 Vulkan-Headers registry metadata
is pinned to ee4343a1f27d9faca189b9ac2c064254e23ba2e2. The typed oracle
reads named members rather than padding, checks guest outputs and
owned-storage guards, and uses 0/1/3 elements only where public optional
count or query semantics allow zero. The flat and nested metadata name
20 roots with selected non-null recognized public pNext nodes, including
ordinary features/properties, format/queue/surface queries and graphics
creation structures. Chains are checked for order, expected typed fields
and termination; where only one selected extension exists, the ordinary
cases are null/single. All other roots remain null-only. Malformed
chains, invalid pointers and actual device resources are not exercised.
This is not exhaustive coverage of all permitted extension combinations
or all opaque-output contracts.
The 149 typed allocator candidates exercise both non-null callbacks
and the ordinary default allocator. The separate create/destroy
allocator fixtures include null as well as two real callback uses.
GL debug registers twice and checks the ordinary null unregister
arguments and pointer results. Vulkan debug callbacks check actual
registration, delivery values and normal destroy handle/allocator
arguments; synthetic host lifetime is not evidence that the product
cannot invoke a destroyed callback.

A C10 entry is counted as tested only after hosted value evidence
and review, regardless of planned coverage. All C10 builds and
measurements run only in hosted CI after the owner-approved full-CI
gate. Fast checks exercise actual source generation and manifest
validation in CI; the local machine does not compile, run tests or
generate/execute fixtures. No component sources or shipping artifacts
are changed.

中文：C10 首批 598 个条目、603 份回执（之后加的 `glDebugMessageCallbackAMD` 在运行 52676873004 量过，一致）。首轮（运行 52621461148，还没有产品修复）592 份一致，
6 份值不对，5 份段错误；修好产品后 603 份全部一致（运行 52638379785）。599 个条目都已登记，每次运行都从原始输出和退出码重算，缺一条或不一致就失败。
带 `#场景` 的条目，自己的值和场景两份都一致才算已测。

