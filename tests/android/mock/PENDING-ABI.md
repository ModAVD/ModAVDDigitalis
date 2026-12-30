# Remaining ABI fixture inventory (libc, libm, libandroid)

Source-only inventory for the first three proxy libraries. Pins: native_bridge_support 3d6ed1bcc2f0be54f92cf40458253647e8891176, translator 293807044be2ea9d714d6dd3a14dde50cddaf584; checked against the real registration tables and the current named forward inventory. This is planning, not measured coverage. Batch 7 first group selects 13 smaller library tables for normal scalar forwarding (716 ordinary and 86 same-signature direct candidates); actual CI verifies the prepared source inventory. The separate dedicated callback and chain fixtures below are included; the next graphics group registers the remaining normal scalar/direct candidates; dynamic and other custom forms still need fixtures. Do not treat an exported symbol, an opaque-pointer test, or a call to a substitute as proof of the handwritten wrapper itself.

Since then most of the names below have been measured, last in run 52621461148 (callbacks, JNIEnv rows, thread, allocator and jump functions). `../checked.txt` and `../not-yet-tested.txt` say what holds now; this file keeps why each form needed a fixture.

## Handwritten wrappers

All 24 primary custom-trampoline rows in these three libraries use more than the ordinary direct scalar template. Batch 5 selects the five native-activity cases below for actual source-wrapper CI checks; the next dedicated batch registers seven callbacks; the other 12 still need dedicated fixtures. An actual source check (libc proxy files and libandroid_trampolines.cc) found that they ignore the incoming HostCode rather than calling a substitutable fake callee. Do not route them through a generic GetTrampolineFunc and claim the custom wrapper passed. The fixture must include the actual wrapper (or a hosted test-only link substitution of its underlying library target), with the original declarations and independent expected observations.

- libc thread/destructor or callback lifecycle: __pthread_cleanup_push, __system_property_foreach, __system_property_read_callback, native_bridge___cxa_thread_atexit_impl, native_bridge_malloc_iterate, pthread_create, pthread_key_create. Require a real synthetic guest callback/context with exact argument/return, null callback where permitted, lifetime and invocation count; use only disposable test state.
- libc mapped guest-thread/structure state: __get_thread_stack_top, pthread_getattr_np, pthread_join. A valid test thread and guest/host mapping, controlled resource lifecycle and typed output buffers are needed. The 12 chained pthread override names are pthread_detach, pthread_getattr_np, pthread_getcpuclockid, pthread_getname_np, pthread_getschedparam, pthread_gettid_np, pthread_join, pthread_kill, pthread_setname_np, pthread_setschedparam, pthread_setschedprio, pthread_sigqueue. Test mapping and actual original marshal-and-call/return semantics on synthetic valid objects, not arbitrary integer-as-pointer inputs.
- libc native_bridge_mallinfo returns a structure; independent complete field/layout comparison is necessary. native_bridge_malloc_info_helper takes ordinary scalar options and FD but directly performs host FILE/resource operations; it needs the actual wrapper with a test-only target and controlled disposable file stream, not a generic fake trampoline.
- libandroid callback wrappers: AChoreographer_postFrameCallback, AChoreographer_postFrameCallbackDelayed, AInputQueue_attachLooper, ALooper_addFd, ASensorManager_createEventQueue, AStorageManager_mountObb, AStorageManager_unmountObb. Use fake service/handles and original wrapper with a recorded guest callback, not a real service or mount.
- libandroid ANativeActivity_finish, ANativeActivity_hideSoftInput, ANativeActivity_setWindowFlags, ANativeActivity_setWindowFormat, ANativeActivity_showSoftInput translate the guest activity structure's host_native_activity field before forwarding. Use the actual Guest_ANativeActivity type and its special GuestArgumentInfo mapping, a valid host activity stand-in, and compare the selected host pointer plus flags/format. Generic opaque-pointer ABI checking cannot cover this.
- Both libandroid and libnativewindow register a chained ANativeWindow_lock override from the actual translator pin's android_api/digitalis_extra_proxy/digitalis_extra_libnativewindow_trampolines.cc (kDigitalisANativeWindowLockOverrideForLibandroid and kDigitalisANativeWindowLockOverride). Neither forward:libandroid:ANativeWindow_lock nor forward:libnativewindow:ANativeWindow_lock belongs in the generic GetTrampolineFunc mock list. The dedicated fixture must use the original DoDigitalisANativeWindowLock and valid synthetic typed buffer/rectangle/window state, independent original host target result/field observations, and controlled stride results, including the planar/nonplanar cases; no real window or graphics service calls in a host mock. Both keys are registered in the dedicated window-chain fixture below; actual hosted receipts are required.
- libm has no primary custom trampoline. The extra math rows (including double) are not reachable guest interceptions in the prior inventory's libc/libm unregistered supplement report; do not make those names checked just because an extra table exists.

Explicit target registrations are separate from handwritten wrappers: libc has the six setjmp/longjmp shapes (_longjmp, _setjmp, longjmp, setjmp, siglongjmp, sigsetjmp), __clone_for_fork and thirteen native_bridge target registrations (aligned_alloc, calloc, exit, free, malloc, malloc_disable, malloc_enable, malloc_usable_size, mallopt, memalign, posix_memalign, realloc, reallocarray). The stock generic marshalling is not the whole operation; valid disposable allocator/process-context fixtures and value/resource observations are needed for actual semantics. Do not invoke real nonreturning or process-state operations in the mock runner. No explicit target-registration measurements in this prefix batch.

## Callback signatures in the ordinary primary table

The following additional libandroid GetTrampolineFunc rows carry function-pointer parameters; they are not in the simple mock catalog. Test callback registration and a controlled invocation through the actual bridge, exact guest and host argument/return values, cookie, applicable null callback, unregister/lifetime behavior (not merely the presence of a pointer).

- AActivityManager_ProcessObserver_setOnForegroundActivitiesChanged
- AActivityManager_ProcessObserver_setOnForegroundServicesChanged
- AActivityManager_ProcessObserver_setOnProcessDied
- AActivityManager_ProcessObserver_setOnProcessStarted
- AActivityManager_addUidImportanceListener
- AChoreographer_postFrameCallback64
- AChoreographer_postFrameCallbackDelayed64
- AChoreographer_postVsyncCallback
- AChoreographer_registerRefreshRateCallback
- AChoreographer_unregisterRefreshRateCallback
- AInputReceiverCallbacks_setKeyEventCallback
- AInputReceiverCallbacks_setMotionEventCallback
- ANativeService_setOnBindCallback
- ANativeService_setOnDestroyCallback
- ANativeService_setOnRebindCallback
- ANativeService_setOnTrimMemoryCallback
- ANativeService_setOnUnbindCallback
- ANpuBuffer_loadAsync
- ANpuManager_AllocRequest_setCookie
- ANpuManager_AllocRequest_setOnAlloc
- ANpuManager_AllocRequest_setOnPreempt
- ASurfaceControl_registerSurfaceStatsListener
- ASurfaceControl_unregisterSurfaceStatsListener
- ASurfaceTransaction_setBufferWithRelease
- ASurfaceTransaction_setOnCommit
- ASurfaceTransaction_setOnComplete
- AThermal_registerThermalHeadroomListener
- AThermal_registerThermalStatusListener
- AThermal_unregisterThermalHeadroomListener
- AThermal_unregisterThermalStatusListener

JNIEnv-taking libandroid rows (also pending; use a real disposable JNI environment and typed references instead of an opaque pointer): AAssetManager_fromJava, AHardwareBuffer_fromHardwareBuffer, AHardwareBuffer_toHardwareBuffer, AInputEvent_toJava, AInputQueue_fromJava, AInputTransferToken_fromJava, AInputTransferToken_toJava, AKeyEvent_fromJava, AMotionEvent_fromJava, ANativeWindow_fromSurface, ANativeWindow_toSurface, APerformanceHint_borrowSessionFromJava, ASharedMemory_dupFromJava, ASurfaceControl_fromJava, ASurfaceTexture_fromSurfaceTexture, ASurfaceTransaction_fromJava.

## Aggregate and variadic boundaries

Within the first three libraries, explicitly distinguish the native_bridge_mallinfo structure return, pthread_sigqueue's union sigval by-value argument and thread mapping, and the five mapped native-activity pointer wrappers above from ordinary pointer marshalling. Validate guest/host type size, alignment, all initialized fields and output/copy-back using real ABI definitions and independent sentinels. An opaque handle is not an aggregate passed by value. Several other already-selected normal pointer signatures refer to structs (e.g. addrinfo, timespec and pthread attributes): their *pointer bit transport* was measured, not their pointee contents or library effects.

No variadic signature is a callable primary row in the selected three-library stock tables. For example printf/open may be advertised libc symbols and resolve, but their variadic call ABI is not verified by symbol resolution nor by these mock tests. Future actual variadic trampoline entries need separate promoted-type and va_list/register-save-area fixtures; inventory those actual registrations before adding tests. Do not count ordinary guest-only exports as host forwards.

中文：以上是本批先行的三库源码盘点，不是新增实测。第 5 条手写 wrapper 尚需独立可替身的真实源文件夹具（不少 wrapper 忽略传入 callee、调用具体宿主；不要拿通用模板顶替）。回调、结构/联合体、JNIEnv、变参各类照上面分开，后续其它库也要逐份盘点，这批不写这些功能用例。

## Batch 7 dedicated custom fixture (registered; CI value gate required)

The seven named libandroid callback wrappers in the handwritten list and both
ANativeWindow_lock keys now have dedicated source-derived tests under
`custom_forwarding.py`, separate from the generic scalar list. This does not
credit any real service/mount/gralloc effects. The fake host target records
outer parameters, real WrapGuestFunction enters the local guest recorder,
and the result must match exact arguments, return and cookie for every
vector. The real chain source has typed local fake allocator targets and both
actual primary/override rows. Complete hosted receipts are required before
any coverage credit; the other handwritten, JNI, general callback and
aggregate paths remain pending.

## Batch 8 normal Vulkan route (measured)

The accepted exact ModAVD/ModAVDDigitalis#71 run
[52431066407](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52431066407)
measured all 5,093/5,093 scalar and 9/9 independent custom mock entries:
83 normal Vulkan void direct and 37 return32, the separate actual Builder
selection cases and signed-16 `glDrawTexsOES`. The coverage summary measured
7,331 keys, with 10,365 pending. The separate host build took 17m48s; the
component job 25m43s; ordinary graphics shared bodies 639/212; actual
shipping hashes matched the committed list. The integrated third
revision (5903d3d, [run 52455157812](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52455157812))
measured 21/21 ordinary dynamic and 28/28 ordinary callback/aggregate
keys (42 and 56 exact vectors) from that pending set, in addition to
5,093/5,093 scalar and 9/9 custom. The strengthened fourth-revision
identity and nonzero-field checks still need exact hosted receipts.
The registry is 7,380 checked and 10,316 pending of 17,696 required.
Actual pNext chain conversion and all other pending dynamic/handwritten
names and real pointee/service semantics remain unmeasured.


## Batch 9 public declaration inventory (first measurement)

The C9 catalogue covers the exact 4,202 previously pending dynamic
names, not merely exports found in a proxy DSO. Independent declaration
sources (public revisions) are:

* JNI libnativehelper android17-release 5b63a7e308ca88c5c4a2a74dfda9c73ed17cfebb,
  Android JNI header include_jni/jni.h.
* Khronos OpenGL-Registry XML 6af574a14089ccfee87efe230ebcdd8742859813,
  EGL-Registry XML aa39a34729e6d20b0b982e279c351976a5c91075.
* ANGLE's public gl_angle_ext.xml and egl_angle_ext.xml
  3520225609ec9b75e347a52147aa219cd7cab44f.
* Android17 Vulkan-Headers registry
  ee4343a1f27d9faca189b9ac2c064254e23ba2e2 (including Android extensions);
  normal Vulkan signatures also compile against the actual public PFN
  declarations. Android17 frameworks/native
  ae266dcb706d083868578cfedce381ef44488a07 supplies
  vulkan/include/vulkan/vk_android_native_buffer.h, including
  VkSwapchainImageUsageFlagsANDROID (VkFlags) and all four ordinary
  Android native-buffer PFNs. The fixture includes it and asserts
  their exact types. Only the SC registry name
  vkGetPhysicalDeviceRefreshableObjectTypesKHR has no regular PFN in
  the Android17 Vulkan-Headers include/vulkan/vulkan_core.h; its
  signature uses the independent XML declaration and ordinary public types.

| Primary classification (disjoint) | EGL/GLES | Vulkan |
| --- | ---: | ---: |
| Ordinary scalar, handle, address transport candidate | 3444 | 231 |
| Function pointer / callback form | 7 | 130 |
| Structure with pNext | 0 | 309 |
| Other structure array | 0 | 41 |
| Other structure | 2 | 20 |
| Other platform / type | 0 | 18 |
| Variadic | 0 | 0 |
| Total pending names catalogued | 3453 | 749 |

Some forms have multiple out-of-scope characteristics; use the primary
classification in c9-procs.tsv to count each named entry once. No actual
pNext chain, structure-array/content, callback or foreign-platform
call is credited by this ordinary batch; typed opaque address transport
does not measure pointee semantics. EGL's Vulkan image-export structure
form remains pending even though its declared parameters include void
pointers. The 527 excluded names remain in the pending list. A genuinely
null product lookup is reported with the lookup call count and source
registration path as an unsupported result, neither a value pass nor
a value failure. All 234 JNI named slots are separately selected.
Candidate count 3,909. In the first complete hosted run 52510545478
(head b9faf858), all groups compiled and all 3,909 keys produced both
vectors. 3,907 matched, two had exact value differences, and none was
unsupported. All 16 actual negative controls passed their failure tests.
All 3,909 now have actual equal-value receipts from corrected C9 head 414d8a18,
run 52518990922. #93 registers the two previously pending ANGLE keys; C10 does not duplicate that ledger change.
The 527 excluded dynamic names remain
outside the C9 ordinary scope.


### Explicit C9 local buffer/input exceptions

The BOUNDED table in c9_procs.py names the public length slots from
Android17 Vulkan-Headers, with no global scalar clamp. These are fixture
input constraints, not evidence that every compatible LP64 wrapper
copies the array. The source generator printCustomTrampolies only needs
Length()/HostArrayHolder for non-compatible inputs; the original
vulkan_trampolines.cc contains the conditional count loop for
vkFreeCommandBuffers. The named input constraints are:

- Element count: vkCmdBeginTransformFeedbackEXT, vkCmdBindShadersEXT,
  vkCmdBindTransformFeedbackBuffersEXT, vkCmdBindVertexBuffers,
  vkCmdBindVertexBuffers2, vkCmdBindVertexBuffers2EXT,
  vkCmdEndTransformFeedbackEXT, vkCmdExecuteCommands,
  vkCmdSetColorBlendEnableEXT, vkCmdSetColorWriteEnableEXT,
  vkCmdSetColorWriteMaskEXT, vkCmdSetCoverageModulationTableNV,
  vkCmdSetDescriptorBufferOffsetsEXT, vkCmdWriteAccelerationStructuresPropertiesKHR,
  vkCmdWriteAccelerationStructuresPropertiesNV, vkCmdWriteMicromapsPropertiesEXT,
  vkFreeCommandBuffers, vkFreeDescriptorSets, vkMergePipelineCaches,
  vkMergeValidationCachesEXT, vkQueueSignalReleaseImageANDROID.
- Byte length or sample-mask size: vkCmdPushConstants,
  vkCmdSetSampleMaskEXT, vkCmdUpdateBuffer,
  vkGetAccelerationStructureHandleNV, vkGetQueryPoolResults,
  vkGetRayTracingCaptureReplayShaderGroupHandlesKHR,
  vkGetRayTracingShaderGroupHandlesKHR, vkGetRayTracingShaderGroupHandlesNV,
  vkWriteAccelerationStructuresPropertiesKHR, vkWriteMicromapsPropertiesEXT.
  For buffer/stride and group-count relationships, the specific
  associated fields are also bounded within the owned 256-byte cell.
- Count pointer: vkEnumeratePhysicalDevices,
  vkGetDisplayPlaneSupportedDisplaysKHR,
  vkGetPhysicalDeviceCalibrateableTimeDomainsEXT,
  vkGetPhysicalDeviceCalibrateableTimeDomainsKHR,
  vkGetPhysicalDeviceRefreshableObjectTypesKHR,
  vkGetPhysicalDeviceSurfacePresentModesKHR, vkGetSwapchainImagesKHR.
- Byte-size pointer: vkGetPipelineCacheData, vkGetShaderBinaryDataEXT,
  vkGetShaderInfoAMD, vkGetValidationCacheDataEXT.
- Ordinary non-callback pointer query enum: glGetPointerv,
  glGetPointervEXT, glGetPointervKHR, because the actual EGL custom
  wrapper distinguishes pointer queries. No real GPU or callback is used.

The 42 Vulkan names and three EGL names above are the only exceptions;
the integer-argument uniqueness guard is still applied per invocation.
No change to the candidate or pending counts.

### C9 ordinary host fixture link audit (second compile revision)

The exact previous four-group CI run 52506015690 reached the linker for
JNI and reported only the four unresolved GuestLoader methods. The other
three groups stopped at the final status print in prepare(), after
generation, before compiling. This is a static dependency inventory, not
a claim that the new full build has already passed.

| Test-only source group / non-header symbol family | Provider in the existing ARM64 host test target |
| --- | --- |
| All four: InitBerberis | libberberis_runtime_arm64; runtime/berberis.cc |
| All four: TranslationCache::GetInstance and backing operations for the inline cache and test entry helpers | libberberis_runtime_primitives (also linked via libberberis_runtime_primitives_arm64); runtime_primitives/translation_cache.cc |
| All four: berberis_RunGeneratedCode, ordinary guest calls, RunGuestCall / ExecuteGuestCall | libberberis_runtime_arm64, including libberberis_runtime_library_arm64; runtime/arm64/run_guest_call.cc and runtime/execute_guest_call.cc |
| JNI and graphics: compiled host/guest function wrapper implementations, registration and MakeTrampolineCallable | libberberis_runtime_primitives and its ARM64 variant; runtime_primitives/guest_function_wrapper_impl.cc, host_function_wrapper_impl.cc, host_function_wrapper_impl_arm64.cc and known_guest_function_wrapper.cc |
| JNI: GuestCall::AddArg*, RunVoid, RunResInt32 and the local guest recorder's MmapForGuest | libberberis_guest_abi_arm64 (guest_abi/arm64/guest_call.cc) and libberberis_kernel_api_arm64 (kernel_api/sys_mman_emulation.cc) |
| JNI: ToGuestJNIEnv, ToGuestJavaVM, WrapGuestJNIFunction, normal JNI table wrappers and locale-helper references | exact copied jni/jni_trampolines.cc, guest_jni_trampolines.cc and the three generated JNI/JVMTI headers; the locally owned fixture supplies GetJMethodShorty and its fake JNI tables |
| JNI only: four missing GuestLoader::GetInstance, GetExportedNamespace, DlSym, DlOpenExt | test-only c9_jni_loader_guard.cc, using the existing declarations; every call logs a GTest failure and aborts, never returns a value or performs a loader operation |
| EGL0/EGL1: LookupProcedure, named fake targets, ordinary EGL and ANGLE lookup wrappers | each group's own generated bridge and case files; product source prefixes are the same as the already tested dynamic_forwarding.py fixture; wrapper runtime provided as above |
| Vulkan: LookupProcedure, fake target, ordinary Vulkan lookup wrappers | own generated Vulkan bridge and case files; same product prefix as dynamic_forwarding.py (including generated vulkan_xml.h), actual public PFNs; wrapper runtime provided as above |
| All four: logging, checks, test registration (including RegisterTest), test assertions and C/C++ runtime | existing libberberis_base / liblog / libbase, cc_test_host GTest / libgmock, host C and C++ runtime |

The host test target already links these runtime, guest-ABI, kernel-API
and proxy-loader static libraries. Its guest-loader unit-test library
contains only guest_loader_arch.cc and the matching arch tests, not the
real loader. Adding the whole libberberis_guest_loader_arm64 would pull
the device/ELF and linker callback sources and additional loader
dependencies, including the tinyloader which is not a dependency of the
current host test target. The C9 fake JVM intentionally uses only its owned
objects and does not implement a loader. The four explicit failure-only
definitions are therefore linked only in the JNI fixture. An accidental
call terminates that isolated candidate with a conspicuous error, not a
successful value receipt. No new product/library behavior or shipping
source is introduced.

To catch a generator failure after source/manifest writing, the hosted
scripts quick check now calls all four actual prepare() entrypoints from
start to return in separate miniature AOSP trees containing their source
inputs and Android.bp. It independently checks the generated filenames,
each source digest, candidate and negative-control inventories, output
count, exact source/header/generated-header/include/flag entries in the
target test-only module and unchanged copied files outside that module.
It also verifies the lexical guards on the resulting written sources.
Only the full hosted compile and run establishes actual link success
and ordinary values.
### C9 first complete value result and ordinary ANGLE correction

The third full attempt (run 52510545478, head
b9faf8586233e486f65c77685ddb654570bb01cf) has the independent raw summary
in the C9 summary artifact 18142213611 and job 162475541339:

| Group | exact observed | exact mismatches | actual negative GTests |
| --- | ---: | ---: | ---: |
| JNI | 234 | 0 | 1 |
| EGL0 | 1720 | 2 | 5 |
| EGL1 | 1722 | 0 | 5 |
| Vulkan | 231 | 0 | 5 |
| Total | 3907 | 2 | 16 |

There were no unsupported lookups and no missing candidate receipts.
Both different values are ordinary public scalar arguments, not a
fixture expectation change. The independent raw summary records:

| Ordinary function | vector 0 expected usage / actual | vector 1 expected usage / actual |
| --- | --- | --- |
| glFramebufferMemorylessPixelLocalStorageANGLE | 0x12347 / 0x2f0b6c80 | 0x81234569 / 0x2f0b6c80 |
| glFramebufferTexturePixelLocalStorageANGLE | 0x12349 / 0x5 | 0x8123456b / 0x5 |

The public ANGLE registry at 3520225609ec9b75e347a52147aa219cd7cab44f
contains the added GLbitfield usage; ANGLE change 380919fd introduced
it. The actual extra table in
src/binary_translation/android_api/digitalis_extra_proxy/digitalis_extra_libegl_trampolines.cc
still used the former two- and four-argument signatures. This correction
uses the existing GLbitfield_t alias for the third and fifth arguments.
The previous ANGLE version ignores the extra argument. The independent
test expected values and actual receipt comparisons are unchanged.

Static public-signature comparison: the 81 named ANGLE/CHROMIUM rows in
the Digitalis extra forwarding sources are in that one EGL file. 80
ordinary WrapAs rows were compared against the pinned ANGLE gl/egl XML
(and eglGetMscRateANGLE against the pinned Khronos EGL XML); scalar width,
signedness, ordering and public pointer ABI type agree in the 78 other
rows. The two corrected rows now also agree statically. Pointer pointee
semantics are not inferred from that ABI comparison. The one custom
glBlobCacheCallbacksANGLE callback signature and its SetProc/GetProc
declarations agree with the ANGLE XML typedefs; it remains outside this
ordinary measured batch. No other mismatching signature was found or
changed. This is a static declaration comparison, not device callback,
structure or graphics-operation verification.

Corrected C9 head 414d8a18684bffdfcdf066e418bc37e60966e7f7, run
52518990922 (job 162501629679), independently measured all 3,909 keys
and 7,818 vectors equal, retaining all 16 real negative controls. The
two remaining ANGLE keys are registered by #93 from that exact receipt,
not from the old source change; this C10 change does not register them again. Memoryless usage: 0x12347, 0x81234569;
texture usage: 0x12349, 0x8123456b. Fresh CI still reparses the independent
raw receipts with verify_raw and the monotonic Android coverage gate.
The 527 excluded forms and other pending entries are not registered.

## C10 remaining graphics ABI classification

See `c10-inventory.tsv` for each of the 664 original names, the exact
product route (direct registered wrapper or procedure-address lookup),
shape and first-measurement/pending reason. Registry evidence for 58
non-Android platform entries is the platform attribute and extension
name in Android17 vk.xml at ee4343a1; vkGetFaultData,
vkGetCommandPoolMemoryConsumption and vkCmdRefreshObjectsKHR are
Vulkan SC, so they are in ../not-tested.tsv as well. The two direct
glGetVkProcAddrNV rows select DoBadTrampoline, which the product replaces
by a stub; ../derived.tsv names its unit test. The AMD callback has a
fixture with its own public signature, was equal in run 52676873004 and is
registered.

The 598 new ordinary candidates (215 flat, 323 nested, 17 separately
typed callbacks and 43 specialized calls, 2,726 planned vectors) were
first measured in run 52621461148. After the product was corrected all of
them were equal (run 52638379785) and are registered. Six compiled groups
retain the original disjoint case names. Selected recognized public
pNext chains and ordinary null/non-null allocators are included, and five
further receipts cover an unknown node in a chain and the Android
hardware-buffer chains of the three direct create/allocate entries.
Malformed chains, remaining uncovered extension combinations and real
platform resources are not included. No declaration-only or mock setup result is registered
as runtime evidence. The exact ordinary failure policy starts empty in
`c10-known-wrong.json`; a subsequently reviewed actual value mismatch
or natural process termination may match it exactly, but remains pending.
Unknown or changed results, repaired values and invalid receipts fail. The two C9 ANGLE entries were observed in actual
corrected-head run 52518990922. The 61 exact platform rows are in
not-tested.tsv. Full scope and limitations are in ../README.md.

