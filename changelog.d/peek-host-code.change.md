只读查询转译缓存时不再分配尚未使用的页表，减少无效初始化。实际性能待测试。
Avoid allocating unused translation-cache child tables on read-only lookups; performance remains to be measured.
