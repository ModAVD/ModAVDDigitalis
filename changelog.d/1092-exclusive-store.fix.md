修复部分多线程游戏和应用偶尔把同一把锁分给两个线程，导致卡死或崩溃 (ModAVD/ModAVD#1092)
Fixed rare hangs and crashes in multithreaded games and apps where two threads could be given the same lock.
