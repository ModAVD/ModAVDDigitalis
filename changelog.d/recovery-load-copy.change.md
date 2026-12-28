让部分内存读取直接写入最终寄存器，减少指针遍历和向量加载的复制。
Avoid register copies after ARM64 pointer and vector loads while preserving fault recovery.
