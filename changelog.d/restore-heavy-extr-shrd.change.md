恢复 Heavy 同源 EXTR 的 SHRD 转译路径，解决同输入混合浮点/整数测试中的性能回退，移除临时 A/B 诊断；保留 Lite 的独立优化。
Restore SHRD lowering for same-source EXTR in Heavy to address the measured mixed FP/integer workload regression, remove temporary A/B diagnostics, and retain the independent Lite optimization.
