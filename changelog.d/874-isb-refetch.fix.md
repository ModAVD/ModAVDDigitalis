修复 ARM64 应用更新代码后，另一线程用 ISB 同步仍可能执行旧代码的问题 (ModAVD/ModAVD#874)
Fix ARM64 apps sometimes running old code after an ISB when another thread updates it (ModAVD/ModAVD#874)
