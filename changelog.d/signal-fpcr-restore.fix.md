修复 ARM64 信号返回后 FPCR/FPSR 与宿主浮点控制不同步的问题，补充嵌套信号和舍入模式回归测试。
Synchronize host floating-point state with restored guest FPCR/FPSR on ARM64 signal return; cover nested signals and rounding modes.
