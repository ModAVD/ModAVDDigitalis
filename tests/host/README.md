# Host signal-lock diagnostics

Normal component builds keep each existing host suite's exit status and full
logs/XML; a failure prints the complete failing suite log and the artifact is
retained without changing any pass/fail criteria.

The weekly Checks run and explicit workflow_dispatch with signal_stress=true
use the host-test binary from that same component build. Five shards claim ten
iterations each (50 total), and each enumerated GuestSignalLock testcase runs
in a fresh process. Only two stress jobs run in parallel. Diagnostic changes
under tests/host also run the suite on their PR.

Manual invocation after the workflow is on main:

```sh
gh workflow run ci.yml --repo ModAVD/ModAVDDigitalis -f signal_stress=true
```

No local setup or emulator is required. The hosted runner collects logs,
exit codes, XML, and the complete case list for every shard. If a testcase is
still running at 15 seconds, it records thread CPU/wait states and attaches
GDB only to processes in that testcase's newly created session. At 30
seconds the outer diagnostic guard terminates its own still-running
process group and reports failure, after giving the test its unchanged
internal >20-second watchdog time to report its real exit/assertion.
GDB runs with a root-owned timeout (-k 1) so the debugger does not survive
a timed-out sudo invocation. The other samples continue; nothing is retried.
The sole longer-lived test is `GuestSignalLock.TwoKindsOfThreads`:
patch 0040 deliberately sleeps for ten 3-second intervals and checks both
threads advance at each interval. Its original 3-second progress assertions
remain unchanged, with the outer diagnostic snapshot at 35 s and termination
at 45 s. All other cases, including WrapHostFunctionsWhileSignalsArrive, keep
the 15-second snapshot and 30-second outer limit; internal test bounds are
unchanged. A debugger snapshot itself may perturb a slow case, so the trace
and elapsed duration are retained together. Repetitions are distinct evidence:
no failed sample is ignored or automatically retried. The final job checks
that all declared cases were observed in every round and fails on missing,
duplicate, or failed results.
