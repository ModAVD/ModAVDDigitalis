只执行一次的信号处理函数，执行后会恢复成默认处理 (ModAVD/ModAVD#1018)
One-shot signal handlers now return to the default action once they have run
