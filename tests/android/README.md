# Android CI checks / Õ«ëÕìô CI µÁïÞ»ò

The first batch boots a **fresh API 37 x86_64 AVD** with KVM and runs a freestanding AArch64 ELF through the **program runner and bridge from the same workflow's pinned component**. It compares all five results against an independent host calculation; a deliberately flipped expected bit must be rejected. The guest waits while the check reads the live executable and library mappings. It does not change the default Android native bridge, execute a system-wide APK, or start a game.

þ¼¼õ©Çµë╣ÕÅ¬Þ»üÕ«×Õ╝Çµ£║ÕÆîµÿ¥Õ╝ÅÞ┐ÉÞíîÕÖ¿þÜäÕ«×µÁïÕÇ╝ÒÇéþ╗äõ╗ÂÕÄïþ╝®Õîàõ©ìÕÅÿ´╝îÕàêÚÇÉµûçõ╗Âµá©Õ»╣Õø║Õ«ÜµæÿÞªü´╝øµ¿íµïƒÕÖ¿ÕåàÕåìµá©Þ┐ÉÞíîÕÖ¿ÕÆîµíÑþÜäµæÿÞªüÒÇüCPU Õ▒×µÇºõ╗ÑÕÅèÕ«×ÚÖàÞ┐øþ¿ïµÿáÕ░äÒÇéÕ«âõ©ìþ¡ëõ║ÄÚ¬îÞ»üõ║åÕ║öþö¿Õ«ëÞúàÒÇüþ│╗þ╗ƒÚ╗ÿÞ«ñµíÑµêûµ©©µêÅÒÇé

## Running / µÇÄõ╣êÞÀæ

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

õ©¡µûç´╝ÜÕÅ¬Õ£¿ÕÅªõ©ÇÕÅ░õ©Çµ¼íµÇº Linux µÁïÞ»òµ£║µêû GitHub runner õ©èÕñìÞÀæÒÇéµ»Åõ©¬Õêåþëçõ¢┐þö¿þï¼þ½ïõ©┤µùÂþø«Õ¢òÕÅèµû░ AVD´╝îõ¢┐þö¿ÕÉîõ©Çõ╗¢ÚÇÜÞ┐ç SHA256SUMS µáíÚ¬îþÜäþ╗äõ╗Â ZIP´╝øapp ÕêåþëçÕàêÞ┐ÉÞíî app/build.sh þöƒµêÉ ARM64 APKÒÇéci.sh Þç¬Õè¿Þ«¥ GPU ÕÅÿÚçÅÒÇüõ©ñõ©¬ featureÒÇüverbose µùÑÕ┐ù´╝îÞ«░Õ¢ò SDK þëêµ£¼ÕÆîÕüÑÕ║ÀÕø×µëº´╝îÕêåÕê½õ╗Ñ ANDROID_SHARD=boot/app Þ┐ÉÞíîÒÇéõ©ìÞªüÕ»╣õ©¬õ║║Þ«¥ÕñçµêûÕÀ▓µ£ëÕ«×õ¥ïõ¢┐þö¿ app ÕêåþëçþÜäÕÅ»ÕåÖþ│╗þ╗ƒµÁüþ¿ïÒÇé
Use a new AVD per run. The script refuses to reuse its guest directory. PR CI uses system-images;android-37.0;google_apis;x86_64. The weekly run also tests the newest API 37 Google APIs x86_64 package in a separate matrix job; that job never runs on PRs. CI records the SDK image ID, installed image and emulator revisions, seed, ABI, hashes, expected and actual output, and a negative control. A missing image, KVM, result or mapping is an error, not a pass. There is no automatic test retry. The bounded SDK adb root and adb unroot reconnect helper makes at most five attempts on a restart-related transport drop or the previous adbd still answering with the old UID. Each call retains every actual outcome; refusal, unrelated errors and exhausted attempts still fail. Root and unroot must verify UID 0 and 2000 respectively.

## Coverage accounting

The denominator is generated from the exact patched build tree, not just the upstream ABI list:

- `resolve:` lists advertised ARM64 ABI symbols. `forward:` lists callable static dispatch, including Digitalis extra registrations that replace a missing/bad primary in ProxyLibraryBuilder. A chained override stays under its existing function's key. Each shipped proxy must have callable entries.
- `var:` comes from `KnownVariable` (including environ, SL/XA IID and media-key slots); its future test must verify the pointer value, not call a function. `proc:` includes both upstream EGL/Vulkan dynamic dispatch and Digitalis kAngleProcs.
- `itf:` lists each interface method registered by OpenSL ES and OpenMAX AL, including custom callback wrappers. `jnienv:` lists all functions in the JNIEnv API JSON; neither interface dispatch is inferred from exported symbols. Device scenarios have an additional explicit list.
- The libc/libm guest stubs deliberately register only a subset of libc/libm's exported functions. Merely adding a host-side extra table cannot intercept an ordinary guest implementation: its ARM64 stub needs an `INIT_INTERCEPTABLE_STUB_FUNCTION` call. CI writes **every unregistered supplement and the reason** to `android-unregistered-extras.tsv`; the current pin has 32 libc and 15 libm extras without that registration. The 12 chained libc pthread overrides do have registered, working primary entries. They remain pending forwards. An unregistered extra for another library, or an unreachable chained override, is an inventory error rather than a silent omission.

Each new coverage key must either be in the independent value receipt and `checked.txt`, or be explicitly pending. Both sets must match the generated denominator exactly, without overlap. Against the base commit, checked keys must still be checked unless genuinely returned to pending with evidence (below) or retired from the source. Device scenario names may not disappear unless their actual retirement is recorded. A newly discovered item may enter the pending list only if it was absent from the previous combined checked/pending denominator and is present in the new source-derived inventory. A removed pending item is not proof of success.

If a previously verified key is actually unstable or the old fixture was discovered to have passed without measuring, append a row to `returned.tsv` (key, TAB, nonempty reason, TAB, GitHub Actions run or job URL for the failing or invalid evidence), move the key from checked to pending, and adjust the specific measurement plan to leave that case pending. Keep it in the source-derived denominator. A journal entry alone cannot waive a still-declared test, a current bad or missing receipt, a platform-health failure, or removal of a device scenario. Entries must exactly match a real checked-to-pending transition against the base; past entries cannot be changed/deleted. A later recheck must meet the original acceptance and a later regression requires new evidence. The reviewer can inspect the referenced CI; the policy checks URL shape and transition, not remote availability. CI separately reports newly returned items, total historical events, and formerly returned keys still pending. Weekly/manual runs without a base do not invent transitions.

Summary counts split resolution-only, fake-host ABI, upstream suite/cases, app scenarios, boot/explicit program, and any other actual named checks. These are disjoint measured-key counts (an aggregate upstream key may encompass several separate case receipts); resolution proves symbol identity only, not a call. A returned key is pending, not a pass.

ÞªåþøûÕêåµ»ìÕÅûÕ«×ÚÖàþ╝ûÞ»æþÜäÕÀ▓µëôÞíÑõ©üµ║Éþáü´╝ÜÞíÑÕààÞí¿µ│¿ÕåîÒÇüANGLE Õè¿µÇüÕàÑÕÅúÒÇüOpenSL ES/OpenMAX AL µÄÑÕÅúµû╣µ│òÕÅè JNIEnv Õà¿Þí¿ÕêåÕê½Þ«íÕàÑ´╝øµò░µì«ÕÅÿÚçÅÕÅªÕêù `var:`´╝îÕ░åµØÑÞªüµá©µîçÚÆêÕÇ╝ÒÇélibc/libm õ©¡µ£¬þö▒ guest stub þÜä INIT þÖ╗Þ«░þÜäÞíÑÕààÚí╣ÚÇÉÕÉìÞ¥ôÕç║Õ£¿ `android-unregistered-extras.tsv`´╝îõ©ìõ╝ÜÞó½Þ»»Õ¢ôõ¢£ÕÀ▓µá©Õ»╣ÒÇéÕ¥àµÁïÕÉìÕìòÕàüÞ«©µû░Õó×µ║ÉþáüÞ»üµÿÄþÜäµ╝ÅÚí╣´╝îõ¢å `checked.txt` õ©¡õ©èõ©ÇþëêÕÀ▓µá©Õ»╣þÜäÚí╣þø«Õ┐àÚí╗þ╗ºþ╗¡ÚÇÜÞ┐ç´╝îÚÖñÚØ×µîëõ©ïµûçÞ┐¢Õèáþ£ƒÕ«×ÚÇÇÕø×Þ«░Õ¢òµêûµ║ÉÕñ┤þí«Õ«×ÚÇÇõ╝æ´╝ø`device-scenarios.txt` õ©ìÞ«©µùáÞ«░Õ¢òÕêáÞíîÒÇéCI Õ»╣ÕÉìÕìòÕñûþ╝║Úí╣ÒÇüÕÉìÕ¡ÿÕ«×µÁïÒÇüÕêáÚÖñÕ£║µÖ»ÒÇüµùáÞ«░Õ¢òþÜäÕÀ▓µá©Úí╣Õø×ÚÇÇÕØçÕêñÕñ▒Þ┤ÑÒÇéÕÉêµ│òµû░Õó×µêûÚÇÇÕø×õ©ìµÿ»ÚÇÜÞ┐çÒÇé

In batch 2 the MAXAL inventory also includes Digitalis's extra GetInterface wrapping (XADynamicInterfaceManagement, XASeek and XAPrefetchStatus); all named SLES callback overrides must match a registered interface method. `javavm:` is generated from WrapJavaVM's five registrations. JVMTI is not part of this Android app/NDK/JNI boundary; the optional agent/debugger interface is outside this denominator, not implicitly passed.

An item genuinely removed from pinned sources (or an intentionally retired device scenario) must have an append-only event in `retired.tsv` (key, TAB, retired or restored, TAB, nonempty reason; legacy two-column rows mean retired). A new retirement must correspond exactly to a disappearance from the previous denominator. When an active retirement returns, append a restored event with a reason; the restored key must again be in the actual denominator and either measured or pending. Historical events cannot be changed or deleted; no event may make a still-exported item optional. This applies to both pending and checked items. On a PR the baseline is the first parent of the actual checked-out GitHub merge commit (not the event's potentially stale base SHA).

Õ«×ÚÖàÕ«ëÞúàþëêµ£¼õ╗Ñ package.xml þÜä localPackage revision õ©║Õçå´╝îõ©Ä sdkmanager --list_installed õ║ñÕÅëµáíÚ¬î´╝øÞ┐£þ½»þø«Õ¢òÕ«úÕæèÕÅè source.properties ÕÅªÞ«░´╝îÕÀ«Õ╝éõ©ìÕåÆÕààÕ«×ÚÖàÕÀ▓Þúàþëêµ£¼ÒÇé

## Android app shard (batch 2)

The fixed and scheduled-latest images now use two independent KVM jobs, each downloading the same component artifact: `boot` retains the freestanding explicit-runner test; `app` uses only a newly created SDK debug AVD's documented writable-system / adb root / adb remount path. It checks the stock identity first, copies exactly the verified component paths (plus the narrow stock binfmt-runner compatibility path used by the Manager), installs the corresponding Android file contexts, changes the unique native bridge build property and reboots. It does not change SELinux policy, invoke a separate verity command, or touch a physical device. The ordinary SDK remount on this disposable userdebug image itself reports verity disabled and overlayfs enabled; that real receipt is retained. A normal remount failure is reported rather than worked around. Both shards use the supported SDK software renderer, 4 GiB RAM and the experimentally verified `-feature GLDirectMem,HasSharedSlotsHostMemoryAllocator -verbose` configuration. The native API 37 mapper *requires* the DMA extension: its fatal-if assertion condition is true when the DMA flag is missing. In the stock-AVD fork-only diagnostic matrix (SDK emulator 37.3.10, API 37.0 Google APIs x86_64 revision 8), both renderer controls disabled both gfxstream features automatically, did not report the extension and reproduced the native SurfaceFlinger assertion. With both features explicitly enabled, each rendering mode kept all three platform PIDs stable, had empty crash buffers and reported the DMA, direct-memory and shared-slot extension tokens in the guest GLES list. This was an SDK environment result independent of Digitalis; the temporary diagnostic workflow is not part of this PR. CI requires the raw final `gfxstreamFeature` values (both 1) and the enabled override lines from the actual verbose emulator log, and verifies all three extension tokens in raw `dumpsys SurfaceFlinger` output. For each boot, including the stock boot before installing the bridge and any planned reboot, the receipt records the SurfaceFlinger, system_server and zygote64 PIDs and boot ID at start and end, plus both crash buffers and guest extension dumps. The full process snapshot (PID, PPID, NAME, ARGS), clock/boot ID and raw Zygote log accompany each endpoint. Identify only the unique init-owned primary zygote, require system_server to be its child and SurfaceFlinger to be uniquely init-owned. A second zygote-named process counts as a normal fork only if its PPID is the same primary and that primary logged its exact child PID; unknown candidates, a second primary or a changed main PID fail. This is needed because a just-forked app is still named `zygote64` until it specializes. Before an intentional reboot, the earlier boot's health evidence must pass and is retained; the next boot must have a different boot ID. A crash before the bridge-install reboot cannot disappear into the next boot's results. Missing evidence, changed PID or any platform crash is an environment failure, not a passed ARM value. A target/fixture error with a stable platform is reported separately. The app shard waits for stable platform services and records failures immediately, without retrying a failed case. Verify the default bridge from the actual zygote's namespace hashes, live maps, property and binfmt interpreter hash before doing any APK testing: a stock-translator result is never credited to Digitalis.

`app/build.sh` builds our Apache-2.0 fixture APK from source with the pinned SDK tools and an ARM64-only JNI library (ELF machine and actual APK ABI checked in CI). Signing is a disposable CI identity. Activity launch produces a numeric marker and is checked alongside ABI and live maps. Each JNI scenario is launched separately via instrumentation, so an application crash or wrong result does not skip the following cases. Type tests marshal Java ÔåÆ native ÔåÆ Java ÔåÆ native ÔåÆ Java, verify distinct callback inputs and typed returns, and test object/UTF, void, overflow into stack arguments, dynamic registration, a native-created attached thread and the translation of pending exceptions. The pinned upstream suites and per-function ABI mocks are covered separately below.

þ¼¼ 2 µë╣ÚÇÜÞ┐çþ£ƒÕ«×Ú╗ÿÞ«ñµíÑÒÇüARM64 APK ÕÆî 14 õ©¬ JNI Õ£║µÖ»ÒÇéapp ÕêåþëçÕàêµá©ÕÄƒþëê AVD ÕüÑÕ║À´╝îÕåìÞúàÕÉîµ¼í CI þ╗äõ╗Â´╝îþö¿ SDK Õ«ÿµû╣ÕÅ»ÕåÖþ│╗þ╗ƒÕÆî adb root/remount µÁüþ¿ï´╝îõ©ìµö╣ SELinux þ¡ûþòÑ´╝øµá© zygote Õ«×ÚÖàµÿáÕ░äÒÇüµûçõ╗ÂµæÿÞªüÒÇüÕ▒×µÇºÕÆî binfmtÒÇéµ»Åõ©Çµ¼íÞ«íÕêÆÚçìÕÉ»ÕëìÕ░üÕ¡ÿÕüÑÕ║ÀÕø×µëº´╝îÚçìÕÉ»ÕÉÄÕåìµ¼íµá©Õ»╣ÒÇéµëÇµ£ëÕêåþëçÕàêµá©Õ«┐õ©╗Õ«×ÚÖà GLDirectMem õ©Ä HasSharedSlotsHostMemoryAllocator ÕØçõ©║ 1´╝îÕ«óõ¢ô GLES µë®Õ▒òÚ¢ÉÕà¿´╝øõ©╗Þ┐øþ¿ï PID/þêÂÕ¡ÉÕà│þ│╗ÒÇüÕÉ»Õè¿ IDÒÇüÕ┤®µ║âþ╝ôÕå▓Úâ¢Õ┐àÚí╗µêÉþ½ïÒÇéþ¼¼ 3 µë╣Þ┐ÿµá©þ£ƒÕ«×Õ«óõ¢ôþÜä sys.system_server.start_count Õ£¿µ»Åµ«ÁÞÁÀµ¡óÕØçõ©║ 1´╝îµúÇµƒÑþ│╗þ╗ƒÞ┐øþ¿ï Java fatal/Watchdog µùÑÕ┐ù´╝îÚü┐ÕàìÕ£¿Úªûõ©¬Õ┐½þàºÕëìÕÀ▓ÕÅæþöƒÚçìÕÉ»Õì┤µ╝ÅÕêñÒÇéboolean ÕÉîµùÂµá© trueÔåÆfalseÒÇüfalseÔåÆtrue´╝îµáêõ╝áÕÅéõ┐ØþòÖÕ«¢þ▒╗Õ×ïÕ╣ÂÕèáþ¬äþ▒╗Õ×ïÕÆîµÁ«þé╣µÀÀµÄÆÒÇéµ»ÅÚí╣þÜäÕÇ╝ÕÆîµòàµäÅµö╣ÚöÖþ╗ôµ×£Úâ¢Õ┐àÚí╗þö▒µ▒çµÇ╗µá©Õ»╣ÒÇé
Each shard writes an independent receipt with `entry`, `expected`, `actual` and `status`, and the SDK revisions. The summary requires every assigned shard identity, exactly one result per assigned entry and the identical installed SDK identity, then compares the actual typed values independently. It lists missing/failing items even if a job crashed. In CI each measured result is deliberately corrupted and must fail the same value comparator; independent full CLI invocations must also reject the corrupted representatives with exit 1. `checked.txt` describes required measurements, not self-reported passes. Nothing becomes checked if the value or actual bridge evidence is absent.



## Pinned upstream suites and mock forwarding (batch 3)

The component job exports the **same patched upstream test source tree**, the pinned AOSP googletest sources and the source manifest, separately from the shipping ZIP. The hosted NDK job builds the original jni_tests, tests_apk and dynamic ARM64 ndk_program_tests sources. The small JNI instrumentation adapter records every actual assertion from the unchanged upstream Java source and compares it against independent host expectations. The APK adapter calls the original native GTest runner one case at a time (exact source list checked by upstream VerifyTestList), retaining actual XML and app maps. The program shard runs the actual ARM64 dynamic binary as the ordinary SDK shell, verifies the compiled case list and the binary hash, and runs each case once in an isolated timed process. Disabled or skipped cases remain visible; a zero exit without the expected executed testcase does not pass. The test-only APK uses a normal supported target SDK; no low-target or platform access bypass is performed. Failures (including obsolete upstream assumptions) are recorded rather than erasing any case. Each of the three suites runs in a separate disposable SDK AVD, with the same strict default bridge proof and pre-reboot health gates.

The first complete run of these upstream fixtures ([Checks 52256504143](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52256504143), head 8c22df1) measured 9/9 JNI methods, 9/11 APK cases and 98/99 dynamic NDK cases. The APK and program GTest inventories are tracked by original per-case IDs (from the actual pinned sources, not a manually shortened list). Of the 107 GTest cases that passed, 106 are independent required measurements; `Arm64CpuFeatures.getauxval_AT_HWCAP2` returns at once under any bridge but libndk_translation, so its pass checks nothing and it stays pending. The two incomplete aggregate scenarios stay pending, as do the three other unresolved cases listed with their exact evidence and reason in `upstream/deferred.tsv`: the API 37 greylisted-library lookup, system-library symbol assertion and the upstream-disabled signal/semaphore case (adb exit 158, no completed GTest XML). Those three are explicitly not run in the current gated batch, not silently skipped or treated as known-correct. Their original failing CI run and raw receipts remain linked; no expectation or platform policy was changed. A new source case must enter the real pending or checked inventory, and each required case must still have a successful raw measured receipt. Remove a deferral only once the case can be measured under its original expectation.

The separate ARM64 dynamic resolver checks **all 2,104 advertised libc/libm/libandroid symbol names** without calling them. Each actual address must be nonzero and `dladdr` must identify the corresponding library; the request list is checked against the exact patched build inventory and its guest hash. This only credits resolution, not invocation.

The mock generator reads the actual patched trampoline registration tables and requires the explicit selected inventory to match exactly. It generates per-function C++ fake host targets in the host test library, with two distinct raw AArch64 argument register sets, recorded host arguments and independent raw return-register expectations. A separate hosted job runs each generated case once, and the final Android summary reconstructs each value from raw test output. This batch selects 477 normal scalar/pointer `GetTrampolineFunc` rows (libc 61, libm 2, libandroid 414). It checks the precise registered marshalling template; these are synthetic host targets, not claims about real library side effects or symbol resolution. The expected values follow the signature in the same registration table, so a signature copied wrongly into that table is not caught here. No selected row uses a double or passes an argument on the stack. Custom/explicit thunks, chained overrides, JNIEnv-specific paths, callbacks, structs and varargs remain in the explicit pending list until dedicated fixtures exercise them. No mock source or test artifact enters the shipped component; pinned hashes must still reproduce.

þ¼¼õ©ëµë╣ÚªûÞ¢«Õ«×µÁï´╝Üõ©èµ©© JNI 9/9´╝îAPK 9/11´╝îÕè¿µÇü NDK 98/99´╝øõ©ñÕÑù GTest ÚÇÜÞ┐ç 107 µØí´╝îÕàÂõ©¡ 106 µØíþï¼þ½ïÚ¬îÕÇ╝´╝ø`getauxval_AT_HWCAP2` Õ£¿ Digitalis õ©ïõ©ÇÕ╝ÇÕºïÕ░▒Þ┐öÕø×´╝îõ╗Çõ╣êõ╣ƒµ▓íµá©´╝îÕÆîµ£¬Õ«îµêÉþÜäµò┤ÕÑùÕ£║µÖ»ÒÇüõ©ëµØíµ£¬ÞºúÕå│þö¿õ¥ïõ©ÇÞÁÀþòÖÕ£¿Õ¥àµÁïÕÉìÕìò´╝êÞºü upstream/deferred.tsv´╝îÕÉ½Õñ▒Þ┤ÑÕÄƒÕøáÕÅèÕÄƒ CI Úô¥µÄÑ´╝ëÒÇéµ▓íµ£ëµö╣ÕÄƒÕêñµì«ÒÇüµö¥Õ«¢þ│╗þ╗ƒÞ«┐Úù«µØâÚÖÉµêûµû░Õó×ÕèƒÞâ¢þö¿õ¥ïÒÇé

Every measured key has an individual deliberate wrong-value check using the exact same comparator as the actual summary, including all new resolve/forward keys. The full CLI also must fail with exit 1 for a representative in each category. Missing raw evidence, a failed shard, or an unexplained unknown key remains red.

õ©¡µûç´╝Üõ©èµ©©õ©ëÕÑùõ╗ÂÕÅûÕÉîµ¼í CI µëôÞ┐çÞíÑõ©üþÜäÕÄƒÕºïµÁïÞ»òµ║ÉÕÆîþø©ÕÉî AOSP gtest´╝îþï¼þ½ï NDK µ×äÕ╗║´╝îõ©ìµö╣þ╗äõ╗ÂÒÇéJNI ÕÄƒµû¡Þ¿ÇÚÇÉÚí╣Þ«░Õ¢òµ£ƒµ£ø/Õ«×ÚÖà´╝øAPK ÕÆîÕè¿µÇüþ¿ïÕ║ÅÚÇÉ GTest þö¿õ¥ïµá©Õ«×ÚÖà XMLÒÇüÞ┐ÉÞíîÕÉìÕÅèþ╗ôµ×£´╝îþ╝║Úí╣ÒÇüÞÀ│Þ┐çÒÇüÞÂàµùÂþàºÕ«×ÕêñÕñ▒Þ┤ÑÒÇéÕ║ôÞ¢¼ÕÅæÕàêÕ»╣ libc/libm/libandroid Õà¿Úâ¿Õ╣┐Õæèþ¼ªÕÅÀÚÇÉõ©¬Õ«×µÁïÞºúµ×É´╝ê2,104 Úí╣´╝ë´╝îÕåìþö¿þ£ƒÕ«×µ│¿ÕåîþÜäÚÇÜþö¿ trampoline ÕÆîÞ«░Õ¢òÕ«×ÕÅé/Þ┐öÕø×ÕÇ╝þÜäÕüçÕ«┐õ©╗ÚÇÉÕç¢µò░µá©õ©ñõ©¬ÕÉæÚçÅ´╝ê477 Úí╣´╝ëÒÇéµ£ƒµ£øÕÇ╝µîëÕÉîõ©ÇÕ╝áµ│¿ÕåîÞí¿ÚçîþÜäþ¡¥ÕÉìþ«ù´╝îÞí¿Úçîþ¡¥ÕÉìµèäÚöÖÕÅæþÄ░õ©ìõ║å´╝øÚÇëõ©¡þÜäÕç¢µò░µ▓íµ£ë double´╝îõ╣ƒµ▓íµ£ëµáêõ©èÕÅéµò░ÒÇéÞ┐ÖÚçîÕÅ¬µÁïµáçÕçåµáçÚçÅ/µîçÚÆê marshalling´╝øþ£ƒÕ«×Õ║ôÕë»õ¢£þö¿ÒÇüÕø×Þ░âÒÇüÕÅ»ÕÅÿÕÅéµò░ÒÇüþ╗ôµ×äõ¢ôÕÆîÞç¬Õ«Üõ╣ë/Úô¥Õ╝ÅÞªåþøûõ╗ìµ£¬Þ«íõ©║ÕÀ▓µÁïÒÇéµëÇµ£ëÕÀÑõ¢£Õ£¿ CI´╝îõ©ÇÚí╣Õñ▒Þ┤Ñõ©ìµÄ®þøûÕàÂÕ«âþï¼þ½ïÚí╣ÒÇé

## Mock ABI extension and regression recording (batch 4)

The pinned stock libc, libm and libandroid selected tables contain no normal scalar signatures with double or more than eight integer or floating arguments. Four explicitly synthetic `mock:abi:` scenarios therefore use the real GetTrampolineFunc template with fake host targets: mixed double/float/register input and a double result; >8 integer/pointer arguments; >8 float/double arguments; and both exhausted banks followed by interleaved byte, short, boolean, int, float, double and pointer stack arguments. AAPCS64 slot placement is computed independently (x0ÔÇôx7 and v0ÔÇôv7; successive eight-byte stack slots for these scalar types, SP aligned to 16). The inputs include negative and nonzero distinct values, zero/null values, and poisoned unused high bits. Each original argument, host call count and raw return are compared, independently, for both vectors. The four generic cases do not credit any new library function or actual side effect. They are named device-independent scenarios in the source-derived denominator; all measured keys still require raw receipts and negative controls.

þ¼¼ 4 µë╣´╝Ü`adb root` ÕÆî `adb unroot` Úâ¢ÕÅ¬Õ£¿µ¡úÕ©©ÚçìÕÉ»Õ»╝Þç┤þÜäþƒ¡µÜéµû¡Þ┐×µùÂµ£ëþòîÚçìÞ»ò´╝îµá©Õ»╣µ£Çþ╗ê UID 0/2000´╝îõ┐ØþòÖµ»Åµ¼íÕø×µëºÒÇéõ╣ïÕëìÕÀ▓µÁïõ¢åþí«Õ«×õ©ìþ¿│µêûÕÅæþÄ░Õñ╣ÕàÀþ®║Þ┐çµùÂ´╝îµèèÞ»ÑÚí╣õ╗Ä checked þº╗Õø×Õ¥àµÁïÕ╣ÂÞ┐¢Õèá `returned.tsv`´╝êµØíþø«ÒÇüÕÄƒÕøáÒÇüÕ»╣Õ║ö CI Úô¥µÄÑ´╝ë´╝øÕÄåÕÅ▓õ©ìÕÅ»Õêáµö╣´╝îµû░Õó×Þ«░Õ¢òÕ┐àÚí╗õ©Ä main þÜäþ£ƒÕ«×ÕÅÿÕîûõ©ÇÞç┤ÒÇéµ¡ñÞ«░Õ¢òõ©ìÕàìÚÖñõ╗ìÕ£¿µëºÞíîþÜäµÁïÞ»òÒÇüõ©ìÚÖìõ¢ÄÕüÑÕ║ÀÚù¿µêûÞªåþøûÕêåµ»ìÒÇéµ▒çµÇ╗Õî║Õêåõ╗àþ¼ªÕÅÀÞºúµ×ÉÒÇüÕüçÕ«┐õ©╗ ABIÒÇüõ©èµ©©µÁïÞ»òÒÇüÕ║öþö¿Õ£║µÖ»ÕÆîÕ╝Çµ£║/þ¿ïÕ║Å´╝øÕÅªÕêùÚÇÇÕø×µò░ÒÇéµû░Õó×Õøøõ©¬ÕÉêµêÉ ABI Õ£║µÖ»´╝îÕÅîþ▓¥Õ║ªÒÇüµò┤µò░Õ»äÕ¡ÿÕÖ¿ÞÇùÕ░¢ÒÇüµÁ«þé╣Õ»äÕ¡ÿÕÖ¿ÞÇùÕ░¢ÒÇüõ©ñÞÇàÞÇùÕ░¢ÕÉÄµÀÀÕÉêþ¬äÕÅéµò░ÞÁ░µáê´╝îÕ«×ÚÖàÞ«░Õ¢òÕ╣Âµá©Õ»╣Õ«îµò┤õ╝áÕÅéÕÆîÞ┐öÕø×ÕÇ╝ÒÇéÕÅ¬Ú¬îÞ»üÕà¼Õ╝ÇþÜäµÖ«ÚÇÜµáçÚçÅ ABI´╝îõ©ìÕú░þº░µû░Õó×Õ║ôÕç¢µò░ÕÀ▓ÚÇÜÞ┐çÒÇé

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

þ¼¼ 5 µë╣´╝Ümock/resolve µÜéþ╝ôÕÉìÕìòÕ┐àÚí╗õ©Ä returned.tsv þÜäþ£ƒÕ«×ÚÇÇÕø×Þ«░Õ¢òÚÇÉÚí╣õ©ÇÞç┤´╝î
µ║Éþø«Õ¢òþÜäÕêåµ»ìõ©ìþ╝®ÕçÅ´╝øµ£¬Õí½þÉåþö▒ÒÇüõ╗ìÕ£¿ÚÇëõ©¡ÕÉìÕìòÒÇüþ╝ûÚÇáµêûÚçìÕñìÞ«░Õ¢òÕØçÕñ▒Þ┤ÑÒÇé
ÕÄƒµÖ«ÚÇÜ mock õ©¡µ╗íÞÂ│ÕÉîÕ║ôÕÉîþ¡¥ÕÉìþÜä direct-adaptor ÕÇÖÚÇëµÿ» libc 6ÒÇülibm 0ÒÇü
libandroid 112´╝îÕà▒ 118 õ©¬´╝øµîëÕ«×ÚÖàþ╗æÕ«ÜÕÆîþöƒµêÉÚÇéÚàìÕÖ¿ÕêåÕê½µÁïõ©ñõ©¬Þ¥ôÕàÑþÜäÕ«×ÕÅéÒÇü
µ¼íµò░ÒÇüÕÄƒÕ»äÕ¡ÿÕÖ¿ÕÅèÞ┐öÕø× PC´╝îõ©Ä C++ Õ░üÚÇüÞ«íµò░ÕêåÕ╝ÇÒÇéõ©ìµÿ»Õ«×ÚÖàÕ║ôÕç¢µò░þÜäõ©ÜÕèíÚ¬îµöÂÒÇé
õ║öµØí ANativeActivity ÕîàÞúàþö¿µ║ÉþáüÕÄƒÕç¢µò░ÕÆîþ£ƒÕ«× guest þ╗ôµ×ä´╝îµá©µÿáÕ░äÕÉÄþÜä host
µîçÚÆêõ©ÄÕÉäõ©¬ÕÅéµò░´╝øcallback þ¡ëÕ░Üµ£¬Þªåþøû´╝îõ©ìµèèµ£¬µÁïÕ¢ôÚÇÜÞ┐çÒÇé

### Bounded extra system_server name observation (batch 5 revision)

[Checks 52360131239, upstream-jni](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52360131239/job/161967055047) failed during the SDK remount boot's terminal snapshot, before the final planned bridge reboot. The earlier and primary system_server identities were still present with start count 1. One extra PPID-1 same-name process appeared only in that terminal process listing. The raw log buffers did not establish its fork origin or subsequent disappearance; that failed run remains failed.

The unique main system_server must have the current primary zygote as parent. Capture its actual kernel process starttime (the clock-tick field 22 of its ordinary /proc stat) as well as PID, parent, boot ID and the existing zygote64 and SurfaceFlinger identities. A PID reuse with a changed starttime, missing main, two zygote-owned candidates, unknown zygote child or changed primary is an immediate failure. For extra same-name rows outside the one zygote-owned system_server only, retain their full PID/PPID/name/args and take up to three further snapshots at one-second intervals. All primary identities and the starttime must agree across the observations and with the accepted boot; all extra same-name candidates must be absent in the final snapshot. Persistence, changed identity, unreadable starttime or missing/tampered evidence is red. Do not retry a case, wait for a replacement main process, or loosen any crash-buffer, start-count, feature, extension, bridge or value check. Raw process, zygote log, clock/boot ID and system_server stat fields through starttime are retained for each observation, including between endpoint captures, and replayed independently in the summary. A failed terminal snapshot is never replaced by a later clean one.

þ¼¼5µë╣õ┐«Þ«ó´╝Ü2026-12-28 þÜä upstream-jni þ¼¼1µ¼íÚçìÕÉ»µ£½þ½»Õç║þÄ░ÚóØÕñûÕÉîÕÉì system_server´╝îµùºÚÖäõ╗Âõ╗àµ£ëÞ┐Öõ©Çµ¼íÞ«░Õ¢ò´╝îµ£¬Þ»üµÿÄµ┤¥þöƒÞÇàµêûõ╣ïÕÉÄµÂêÕñ▒´╝îµùºÞ¢«õ╗ìÕñ▒Þ┤ÑÒÇéõ©Ñµá╝Þ«ñÕ¢ôÕëì zygote64 õ©ïÕö»õ©Çõ©╗ system_server´╝îPIDÒÇüÕ«×ÚÖàÕåàµá©ÕÉ»Õè¿µùÂÕê╗´╝êstat þ¼¼22Õ¡ùµ«Á´╝ëÒÇüÕàÂõ╗ûõ©╗Þ┐øþ¿ï/boot ID ÕëìÕÉÄõ©ìÕÅÿÒÇéÕÅ¬Õ»╣ÚØ×õ©╗ÕÉîÕÉìÚí╣ÚÜöþ║ªõ©ÇþºÆÕñìµïìµ£ÇÕñÜõ©ëµ¼í´╝îÕ┐àÚí╗Õ«îÕà¿õ©ìÕåìÕç║þÄ░µëìÞ┐ç´╝øõ©╗Þ┐øþ¿ïµö╣ÕÅÿÒÇüÚóØÕñûõ╗ìÕ£¿ÒÇüõ©ñõ©¬õ©╗ÕÇÖÚÇëµêûÞ»üµì«þ╝║Õñ▒õ©ÇÕ¥ïþ║óÒÇéÕÄƒÕºïÚªûµ¼íÕÆîÕñìµïìÞ«░Õ¢òÒÇüµíêõ¥ïõ╣ïÚù┤ÞºéÕ»ƒÚâ¢þòÖÕ¡ÿÕ╣Âþï¼þ½ïÕø×µö¥´╝îõ©ìÚçìÞ»òµÁïÞ»ò´╝îõ©ìÚÖìõ¢ÄÕÄƒÕüÑÕ║ÀÚù¿µêûµò░ÕÇ╝Õêñµì«ÒÇé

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

þ¼¼7µë╣þ¼¼õ©Çþ╗ä´╝ÜµîëÞí¿ÕÉ»þö¿13õ©¬Þ¥âÕ░ÅÕ║ôþÜäÕ«×ÚÖàµÖ«ÚÇÜµáçÚçÅ/µîçÚÆêõ©╗Þí¿ÕÇÖÚÇë716µØíÒÇü
ÕÉîþ¡¥ÕÉìþöƒµêÉþø┤µÄÑÞ░âþö¿86µØí´╝îÚÇÉÕÉìÕÅîÕÉæÚçÅ´╝îµîëµ£ÇÕñÜ64õ¥ï/C++þ╝ûÞ»æÕìòÕàâÕêåþëç´╝ø
ÕÅª9õ©¬þ£ƒÕ«× Builder ÚÇëµï®Õ£║µÖ»ÚÇÉþ¼ªÕÅÀµá©ÒÇéÕ«×ÚÖàÞ┐ÉÞíî Builder+InterceptSymbol
ÕÆîÕ«ëÞúàÕÉÄþÜäµÁïÞ»òÕîàÞúà´╝îÕÇƒµùáþ£ƒÕ«×õ©ÜÕèíõ¢£þö¿þÜäµ£¼Õ£░µÁïÞ»ò DSO þÜäÕÅ»ÞºéµÁïÕ░üÚÇüÕç¢µò░
ÕÆîþø«µáçÕø×µëºÕî║Õê½þø┤µÄÑ/µÖ«ÚÇÜÞÀ»´╝îÕîàµï¼õ©ìÕÉîþ¡¥ÕÉìÒÇüµÿ¥Õ╝Åþø«µáçÒÇüµÁ«þé╣ÒÇüÞªåþøûÒÇü
þï¼þ½ïÕìòÞí¿ÕÆîþø«µáçþ╝║Õñ▒´╝øõ©ìÞ»╗þºüµ£ëþèÂµÇüÒÇüõ©ìÚçìþ«ùÞºäÕêÖÕåÆÕààþ╗ôµ×£ÒÇé
ÕÉäµÁïÞ»òÕØçõ©║ CI Õñ╣ÕàÀ´╝øÕñºÕø¥Õ¢óÕ║ôÕÆîõ©ñõ©¬ ANativeWindow_lock Úô¥Õ╝ÅÒÇüõ©âõ©¬Õø×Þ░âþÜäþï¼þ½ïÕñ╣ÕàÀÞºüõ╗Ñõ©ïÕÉäÞèé´╝îÕØçÚí╗Õ«îµò┤ CI ÕÇ╝Õø×µëºÒÇé#65 þ▓¥þí« CI Õ«×µÁï component 25m02sÒÇü1,415/1,415 µØíÚÇÜÞ┐çÒÇüall-checks Õà¿þ╗┐Õ╣ÂÕÀ▓ÕÉê´╝øµû░Õó×õ┐«Þ«óÕÅªþ¡ëÕ«×µÁïÒÇé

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

The exact #69 run is the last measured baseline. Batch 8 separates the
Android forwarding-specific generated host fixture from the distribution
component job. Both hosted jobs fetch the same pinned source and apply the
same product changes. The test job derives a private host-only sibling of
the pinned packaging build entry point, checking the exact target block and
build invocations before selecting the existing ARM64 host test target. The
distribution job no longer generates Android test-only sources and keeps its
original shipping bundle, host tests, Linux runner, and unchanged
`SHA256SUMS` comparison. The Android forwarding runner compares the two
source-pin receipts and verifies the host fixture archive's hashes before
executing either independent fixture. The new compile job is a required
dependency of both forwarding and all-checks. Actual shipping hash equality
and the two wall times still require the new full CI; source separation is
not itself a measurement.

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
The source-derived selected plan is now 5,093, with nine independent
custom cases unchanged. Required=17,696, declared checked=7,331,
pending=10,365, scenarios=1,712. These are registry counts until exact
hosted CI verifies every raw value and the existing coverage/negative
controls. Dynamic proc-address, specialized array paths, other handwritten
callbacks/aggregates and actual graphics operations are deliberately not
part of this batch.

## Batch 8 follow-up: ordinary dynamic graphics procedures (draft)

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
full hosted CI must establish compilation, shipping hash equality and
every raw result before any coverage credit. Every case emits an exact
separate receipt including actual length, two required vectors, success
identity and independent expected/actual values. Results are classified
as `dynamic-procedure`; the earlier scalar and handwritten test groups
and all-key negative comparisons remain mandatory. Required=17,696,
declared checked=7,380, pending=10,316; these are registry counts only.
Other procedure names, handwritten callbacks, structures and variadics
remain pending, with their own subsequent batches.

## Batch 8 follow-up: remaining ordinary callbacks and aggregate return (draft)

This separate test-only batch from #71 selects 28 previously pending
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
tables. Variadic declarations are independently inventoried from actual
public API metadata versus primary registrations; a guest-only exported
declaration is never credited as executed. No new variadic key is
declared checked. Other camera capture/extended structures, complex
parcel/allocator callbacks and special typed paths remain pending.

The independent host artifact has per-case raw expected/actual receipts,
exact vector length, success record and statuses. The coverage summary
classifies `ordinary-callback` and `aggregate-return` separately and
retains the old scalar/custom tests and every negative control. Counts
required=17,696 / declared checked=7,380 / pending=10,316 are the planned
registry, not measured success. The full hosted CI and original shipping
SHA comparison must still run after maintainer approval.
