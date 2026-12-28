ARM64 浮点成对相加时只计算有效输入，避免未用元素改变异常标志。
Add only the active ARM64 FADDP pairs so unused lanes do not raise floating-point exceptions.
