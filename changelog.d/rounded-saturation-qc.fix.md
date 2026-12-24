修复部分向量舍入饱和移位未累计 FPSR.QC 的问题，并补齐有符号和无符号路径的边界测试。
Preserve cumulative FPSR.QC for rounded saturating vector shifts and add signed/unsigned edge-case regression coverage.
