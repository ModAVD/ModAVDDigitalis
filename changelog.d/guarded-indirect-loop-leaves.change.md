ARM64 热点循环反复间接调用同一短整数函数时校验目标并内联，目标变化时继续正常分派。
Check a stable ARM64 indirect call at loop entry and recheck each iteration if the target can change.
