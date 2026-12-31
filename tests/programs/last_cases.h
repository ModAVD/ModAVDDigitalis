/* SPDX-License-Identifier: Apache-2.0 */
/* The names of the cases in the last_*_cases.h files. */
#include "last_file_cases.h"
#include "last_io_cases.h"
#include "last_socket_cases.h"
#include "last_process_cases.h"
#include "last_query_cases.h"
#include "last_signal_cases.h"
#include "last_memory_cases.h"

static void last_named_case(const char *arg) {
    if (b6_has_prefix(arg, "neg-")) { d13_negative = 1; arg += 4; }
    if (same_string(arg, "last-path-permissions")) last_path_permissions();
    else if (same_string(arg, "last-path-names")) last_path_names();
    else if (same_string(arg, "last-directory-queries")) last_directory_queries();
    else if (same_string(arg, "last-extended-attributes")) last_extended_attributes();
    else if (same_string(arg, "last-open-flags")) last_open_flags();
    else if (same_string(arg, "last-library-names")) last_library_names();
    else if (same_string(arg, "last-library-name-short")) last_library_name_short();
    else if (same_string(arg, "last-library-name-directory")) last_library_name_directory();
    else if (same_string(arg, "last-main-image-path")) last_main_image_path();
    else if (same_string(arg, "last-cpuinfo")) last_cpuinfo();
    else if (same_string(arg, "last-positioned-io")) last_positioned_io();
    else if (same_string(arg, "last-file-ranges")) last_file_ranges();
    else if (same_string(arg, "last-whole-sync")) last_whole_sync();
    else if (same_string(arg, "last-device-errors")) last_device_errors();
    else if (same_string(arg, "last-close-forms")) last_close_forms();
    else if (same_string(arg, "last-descriptor-limits")) last_descriptor_limits();
    else if (same_string(arg, "last-memory-files")) last_memory_files();
    else if (same_string(arg, "last-epoll-control")) last_epoll_control();
    else if (same_string(arg, "last-epoll-output")) last_epoll_output();
    else if (same_string(arg, "last-epoll-null-idle")) last_epoll_null_idle();
    else if (same_string(arg, "last-epoll-null-ready")) last_epoll_null_ready();
    else if (same_string(arg, "last-readiness")) last_readiness();
    else if (same_string(arg, "last-counters-and-notices")) last_counters_and_notices();
    else if (same_string(arg, "last-pipe-forms")) last_pipe_forms();
    else if (same_string(arg, "last-moving-data")) last_moving_data();
    else if (same_string(arg, "last-fcntl-leases")) last_fcntl_leases();
    else if (same_string(arg, "last-fcntl-queries")) last_fcntl_queries();
    else if (same_string(arg, "last-udp")) last_udp();
    else if (same_string(arg, "last-tcp")) last_tcp();
    else if (same_string(arg, "last-datagram-pair")) last_datagram_pair();
    else if (same_string(arg, "last-stream-pair")) last_stream_pair();
    else if (same_string(arg, "last-clone-flags")) last_clone_flags();
    else if (same_string(arg, "last-clone-refused")) last_clone_refused();
    else if (same_string(arg, "last-clone-thread-refused")) last_clone_thread_refused();
    else if (same_string(arg, "last-clone-shared-memory")) last_clone_shared_memory();
    else if (same_string(arg, "last-clone-same-stack")) last_clone_same_stack();
    else if (same_string(arg, "last-clone-link")) last_clone_link_register();
    else if (same_string(arg, "last-clone-null-parent-tid")) last_clone_null_parent_tid();
    else if (same_string(arg, "last-fork-with-threads")) last_fork_with_threads();
    else if (same_string(arg, "last-clone3-processes")) last_clone3_processes();
    else if (same_string(arg, "last-child-control")) last_child_control();
    else if (same_string(arg, "last-orphan")) last_orphan();
    else if (same_string(arg, "last-child-accounting")) last_child_accounting();
    else if (same_string(arg, "last-ptrace-memory")) last_ptrace_memory();
    else if (same_string(arg, "last-ptrace-registers")) last_ptrace_registers();
    else if (same_string(arg, "last-identity-queries")) last_identity_queries();
    else if (same_string(arg, "last-limit-queries")) last_limit_queries();
    else if (same_string(arg, "last-scheduler-queries")) last_scheduler_queries();
    else if (same_string(arg, "last-getcpu")) last_getcpu();
    else if (same_string(arg, "last-clock-forms")) last_clock_forms();
    else if (same_string(arg, "last-clock-bad-output")) last_clock_bad_output();
    else if (same_string(arg, "last-sleeps")) last_sleeps();
    else if (same_string(arg, "last-timers")) last_timers();
    else if (same_string(arg, "last-interval-timers")) last_interval_timers();
    else if (same_string(arg, "last-timer-descriptors")) last_timer_descriptors();
    else if (same_string(arg, "last-signal-permissions")) last_signal_permissions();
    else if (same_string(arg, "last-robust-list")) last_robust_list();
    else if (same_string(arg, "last-futex-bad-pointer")) last_futex_bad_pointer();
    else if (same_string(arg, "last-seccomp-queries")) last_seccomp_queries();
    else if (same_string(arg, "last-sigaction-forms")) last_sigaction_forms();
    else if (same_string(arg, "last-sigaction-bad-new")) last_sigaction_bad_new();
    else if (same_string(arg, "last-sigaction-bad-old")) last_sigaction_bad_old();
    else if (same_string(arg, "last-abort-handler")) last_abort_handler();
    else if (same_string(arg, "last-abort-ignored")) last_abort_ignored();
    else if (same_string(arg, "last-abort-from-thread")) last_abort_from_thread();
    else if (same_string(arg, "last-abort-from-process")) last_abort_from_process();
    else if (same_string(arg, "last-abort-blocked")) last_abort_blocked();
    else if (same_string(arg, "last-siginfo-without-handler")) last_siginfo_without_handler();
    else if (same_string(arg, "last-signal-restorers")) last_signal_restorers();
    else if (same_string(arg, "last-counting-restorer")) last_counting_restorer_case();
    else if (same_string(arg, "last-explicit-return")) last_explicit_return();
    else if (same_string(arg, "last-context-stack-pointer")) last_context_stack_pointer();
    else if (same_string(arg, "last-context-frame-chain")) last_context_frame_chain();
    else if (same_string(arg, "last-context-bad-magic")) last_context_bad_magic();
    else if (same_string(arg, "last-terminate-self")) last_terminate_self();
    else if (same_string(arg, "last-signal-bad-masks")) last_signal_bad_masks();
    else if (same_string(arg, "last-signal-queue")) last_signal_queue();
    else if (same_string(arg, "last-two-signals")) last_two_signals();
    else if (same_string(arg, "last-altstack-size")) last_altstack_size();
    else if (same_string(arg, "last-altstack-autodisarm")) last_altstack_autodisarm();
    else if (same_string(arg, "last-altstack-bad-new")) last_altstack_bad_new();
    else if (same_string(arg, "last-altstack-bad-old")) last_altstack_bad_old();
    else if (same_string(arg, "last-break")) last_break();
    else if (same_string(arg, "last-advice")) last_advice();
    else if (same_string(arg, "last-locked-pages")) last_locked_pages();
    else if (same_string(arg, "last-mapping-forms")) last_mapping_forms();
    else if (same_string(arg, "last-protection-forms")) last_protection_forms();
    else if (same_string(arg, "last-high-half")) last_high_half();
    else if (same_string(arg, "last-executable-pages")) last_executable_pages();
    else if (same_string(arg, "last-maps-descriptor")) last_maps_descriptor();
    else if (same_string(arg, "last-membarrier")) last_membarrier();
    else if (same_string(arg, "last-patch-while-running")) last_patch_while_running();
    else if (same_string(arg, "last-exec-environment")) last_exec_environment();
    else if (same_string(arg, "last-exec-bad-pointers")) last_exec_bad_pointers();
    else if (same_string(arg, "last-exec-bad-environment")) last_exec_bad_environment();
    else return;
    finish(EXIT_STATUS);
}
