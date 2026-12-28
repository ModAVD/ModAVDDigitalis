应用反复修改相邻内存页时，ARM64 热代码不再不停重新翻译、最后变慢或闪退 (ModAVD/ModAVD#1008)
ARM64 code next to memory an app keeps changing is no longer retranslated until the app slows down or crashes
