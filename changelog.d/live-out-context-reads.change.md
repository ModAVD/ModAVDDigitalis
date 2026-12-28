后续代码还要使用已读出的 ARM64 寄存器值时，避免比较和运算再次读取同一位置。
Avoid reloading ARM64 register values for comparisons and arithmetic when a successor still needs them.
