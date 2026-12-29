# Remaining ABI fixture inventory (libc, libm, libandroid)

Source-only inventory for the first three proxy libraries. Pins: native_bridge_support 3d6ed1bcc2f0be54f92cf40458253647e8891176, translator 293807044be2ea9d714d6dd3a14dde50cddaf584; checked against the real registration tables and the current named forward inventory. This is planning, not measured coverage. Batch 7 first group selects 13 smaller library tables for normal scalar forwarding (716 ordinary and 86 same-signature direct candidates); actual CI verifies the prepared source inventory. The separate dedicated callback and chain fixtures below are included; the next graphics group registers the remaining normal scalar/direct candidates; dynamic and other custom forms still need fixtures. Do not treat an exported symbol, an opaque-pointer test, or a call to a substitute as proof of the handwritten wrapper itself.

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
Candidate registration count 3,909; not yet measured or accepted,
and none is moved out of the verified pending ledger in the initial run.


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
