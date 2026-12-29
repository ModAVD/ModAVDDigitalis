# 补丁 / Patches

本目录下的补丁打到 `frameworks/libs/binary_translation`，`native_bridge_support/` 下的补丁打到 `frameworks/libs/native_bridge_support`。两组都按 `NNNN-<名字>.patch` 的编号顺序应用，各自从 `0001` 起连续编号。增删补丁时，在同一个 PR 里改下面的表。

Patches here apply to `frameworks/libs/binary_translation`. Those under `native_bridge_support/` apply to `frameworks/libs/native_bridge_support`. Each series is applied in numeric order and uses `NNNN-<name>.patch` filenames numbered from `0001` without gaps. Update the tables below in the same PR when adding or removing a patch.

「轻量翻译器」翻译得快，先用它；「优化翻译器」翻译得慢，生成的代码更快，用于热点代码。

The lite translator translates quickly and is used first. The optimizing translator takes longer, produces faster code and is used for hot code.

## 信号、派生和多线程 / Signals, fork and threads

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0012-fork-while-translating`](0012-fork-while-translating.patch) | 应用派生子进程时先等其他线程的翻译告一段落，子进程不会再卡在它们留下的锁上。 | When an app forks, it first waits until other threads are out of the translator's locks, so the child no longer hangs on them. |
| [`0013-atomic-faults`](0013-atomic-faults.patch) | 优化翻译器里的原子指令访问坏地址时，信号能到应用自己的处理函数。 | When an atomic instruction in the optimizing translator hits a bad address, the signal reaches the app's own handler. |
| [`0016-signal-state`](0016-signal-state.patch) | 信号处理函数看到的条件标志放在 ARM 规定的位置，改了也会生效；返回后恢复应用的浮点舍入方式；修复处理信号时的两处死锁。 | Signal handlers find the condition flags where ARM puts them and can change them, the app's rounding mode is restored after a handler returns, and two deadlocks in signal handling are fixed. |
| [`0019-signal-fp-state`](0019-signal-fp-state.patch) | 信号处理函数改了 FPCR 或 FPSR，返回后会生效；被打断的是 x86 代码时，只改处理函数动过的部分。 | Changes a signal handler makes to FPCR or FPSR take effect after it returns; if it interrupted x86 code, only what the handler changed is applied. |
| [`0028-signal-safe-locks`](0028-signal-safe-locks.patch) | 转译层拿着锁时来的信号，等锁放开再交给应用的处理函数，用信号暂停线程（Unity 的垃圾回收就这样做）时不会因此卡住；子进程不再卡在其他线程留下的锁上；多个线程同时映射内存时，代码页不再丢失可执行标记。 | A signal that arrives while the translation layer holds a lock reaches the app's handler once the lock is released, so stopping threads with signals, as Unity's garbage collector does, no longer hangs because of it. A forked child no longer hangs on locks other threads held, and code pages no longer lose their executable mark when several threads map memory at once. |
| [`0040-signal-lock-order`](0040-signal-lock-order.patch) | 修复信号到达时线程查找自己、派生子进程时可能出现的几处死锁；应用派生的子进程里不启动后台优化线程。 | Fixes several possible deadlocks when a thread looks itself up as a signal arrives and when a process forks. A child forked by the app does not start the background optimizer thread. |
| [`0047-small-races`](0047-small-races.patch) | 修正两处多线程同时读写的小问题。 | Fixes two small issues when several threads read and write at the same time. |
| [`0068-isb-refetch`](0068-isb-refetch.patch) | 两层翻译器都在 `ISB` 处结束当前翻译，重新查找下一条指令，避免继续执行其他线程已替换的旧代码。 | Both translators end the region at `ISB` and look up the next instruction again, so they see code replaced by another thread. |
| [`0069-guest-fork-locks`](0069-guest-fork-locks.patch) | 派生子进程时保护回调包装表。不共享内存的 `CLONE_VFORK` 也保护各张表，并让父进程的其他线程继续运行。共享内存的独立进程可能比创建者活得更久，两边改用同步优化。 | Protects the callback cache across fork. A `CLONE_VFORK` that copies memory also protects the other tables while allowing other parent threads to continue. When a process shares memory and can outlive its creator, both use synchronous optimization. |
| [`0071-libc-fork-locks`](0071-libc-fork-locks.patch) | 应用通过 libc 的 `fork()` 派生子进程时，也按相同顺序锁住转译层的各张表，子进程会清掉其他线程未完成的翻译。 | Host `fork()`, including calls from the guest libc proxy, locks the runtime tables in the same order as `clone`. The child discards unfinished translations from other threads. |
| [`0130-signal-frames`](0130-signal-frames.patch) | ARM64 应用给自己发信号时，处理函数能读到系统调用的返回值和下一条指令地址。保留被中断时的信号掩码，允许 sigaltstack 共用输入输出缓冲区。 | Deliver self-signals after the ARM64 syscall returns. Save the interrupted mask and handle aliased sigaltstack buffers. |
| [`0131-arm64-trap-info`](0131-arm64-trap-info.patch) | ARM64 断点和非法指令报告各自的信号、原因和指令地址。应用主动发出的信号保留发送方信息。 | Report the signal, code and faulting PC for ARM64 breakpoints and illegal instructions. Keep sender information on signals sent by the app. |

## 浮点 / Floating point

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0001-lite-fp32`](0001-lite-fp32.patch) | 轻量翻译器的单精度融合乘加改走已有的软件实现，结果和 ARM 一致。 | Single-precision fused multiply-add in the lite translator uses the existing software path, so results match ARM. |
| [`0003-lite-fp-estimate`](0003-lite-fp-estimate.patch) | `FRECPE` / `FRSQRTE`（倒数、平方根倒数估算）由翻译后的代码直接调用现有实现，不再逐条退回解释器；估算值改为查表，结果逐位不变。 | Translated code calls the existing `FRECPE` / `FRSQRTE` (reciprocal and reciprocal square-root estimate) implementation directly instead of leaving for the interpreter each time. The estimate now comes from a table; results are bit-identical. |
| [`0004-lite-flags-and-fma`](0004-lite-flags-and-fma.patch) | 轻量翻译器把条件标志留在 x86 标志寄存器里，用到时才写回；单精度融合乘加改用 FMA3，逐次检查结果，可能和 ARM 不同的情况再走软件实现。 | The lite translator keeps the condition flags in the x86 flags register and writes them back only when needed. Single-precision fused multiply-add uses FMA3, checks every result, and takes the software path where it could differ from ARM. |
| [`0011-heavy-fp`](0011-heavy-fp.patch) | 优化翻译器在循环里把标量浮点留在寄存器中，浮点比较直接接到跳转和选择上，除法、转换、估算不再绕路；修复无符号整数转单精度时的重复舍入。 | The optimizing translator keeps scalar floating point in registers inside loops, feeds floating-point compares straight into branches and selects, and keeps division, conversions and estimates in line. Fixes double rounding when converting unsigned integers to single precision. |
| [`0015-fp-environment`](0015-fp-environment.patch) | `FRINTX`、`FRINTI` 按应用设的舍入方式取整；优化翻译器不再漏掉浮点比较的“无效操作”标志。 | `FRINTX` and `FRINTI` round the way the app has selected, and the optimizing translator no longer loses the Invalid Operation flag of floating-point compares. |
| [`0022-pairwise-min-max`](0022-pairwise-min-max.patch) | 轻量翻译器直接翻译向量的成对最大、最小值（`FMAXP`、`FMINP` 等），用到它们的循环因此能进优化翻译器；修正最大、最小值指令在清零模式下的结果和多置的“无效操作”标志。 | The lite translator translates pairwise vector maximum and minimum (`FMAXP`, `FMINP` and so on), so loops with them reach the optimizing translator. Fixes the results of maximum and minimum instructions in flush-to-zero mode, and Invalid Operation flags they set without a reason. |
| [`0041-fp-rounding-fixes`](0041-fp-rounding-fixes.patch) | 解释器按元素做双精度标量 `FMLA`、`FMLS` 时只舍入一次。翻译后的 `FADD`、`FMUL` 保留操作数顺序，两个操作数都是安静 NaN 时返回第一个。 | The interpreter rounds double-precision scalar `FMLA` and `FMLS` by element only once. Translated `FADD` and `FMUL` preserve operand order so the first of two quiet NaNs wins. |
| [`0042-scalar-fp-loops`](0042-scalar-fp-loops.patch) | 优化翻译器在浮点循环里少清寄存器高位、少复制寄存器。 | The optimizing translator clears upper register parts and copies registers less often in floating-point loops. |
| [`0043-fp-selects-and-steps`](0043-fp-selects-and-steps.patch) | 优化翻译器用更少的指令翻译 `FCSEL`、`FRECPS`、`FRSQRTS`、`EXT`、`MOVI` 和 `FABD`。 | The optimizing translator needs fewer instructions for `FCSEL`, `FRECPS`, `FRSQRTS`, `EXT`, `MOVI` and `FABD`. |
| [`0070-fp-consistency`](0070-fp-consistency.patch) | 支持 FMA3 时，解释器用硬件算双精度融合乘加，否则仍用系统 `fma()`。修正浮点比较、取整和信号返回时的状态，以及解释器对 NaN 的选择。 | The interpreter uses hardware for double-precision fused multiply-add with FMA3 and keeps the system `fma()` otherwise. Fixes floating-point comparisons, rounding, state on signal return and NaN selection in the interpreter. |
| [`0104-fccmp-fallback`](0104-fccmp-fallback.patch) | 优化层仅在连续的 FCCMP 或 FCCMPE 中按已知 NZCV 选择后续路径。单次比较后接条件跳转仍共用原有判断。 | Heavy uses known NZCV values in chains of FCCMP or FCCMPE. A single compare followed by B.cond keeps its shared test. |
| [`0116-active-faddp-pairs`](0116-active-faddp-pairs.patch) | ARM64 浮点成对相加时只计算有效输入，避免未用元素改变异常标志。 | Add only the active ARM64 FADDP pairs so unused lanes do not raise floating-point exceptions. |
| [`0117-repeat-input-faddp`](0117-repeat-input-faddp.patch) | 加快 ARM64 四个单精度浮点数的成对求和，输入向量相同时只读取一次。 | Speed up ARM64 pairwise sums of four floats by reading a repeated vector operand once. |
| [`0126-half-fmov`](0126-half-fmov.patch) | 修正半精度寄存器与通用寄存器之间的 FMOV，只传递低 16 位并清零目标其余位。 | Move only the low 16 bits between half-precision and general registers with FMOV and clear the remaining destination bits. |
| [`0128-frsqrts-overflow`](0128-frsqrts-overflow.patch) | 单、双精度 FRSQRTS 在折半后舍入，避免中间溢出，并修正特殊输入的结果和异常标志。 | Round single- and double-precision FRSQRTS after halving to avoid intermediate overflow and handle special values and flags. |
| [`0129-fp-estimates`](0129-fp-estimates.patch) | 修正半精度、单精度和双精度 FRECPE、FRSQRTE 的估算值及异常标志。 | Correct reciprocal and reciprocal square root estimates and exception flags for half, single and double precision. |
| [`0121-lite-ucvtf`](0121-lite-ucvtf.patch) | 轻量翻译器执行 `UCVTF .2S/.4S` 时只舍入一次，`SCVTF/UCVTF .2S` 的高两路不再影响浮点异常标志。 | Round unsigned 32-bit vector conversions to float once in the lite translator. Ignore inactive lanes in two-lane signed and unsigned conversions. |

## 整数、向量和加密指令 / Integer, vector and crypto instructions

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0005-crypto-extensions`](0005-crypto-extensions.patch) | SHA-1、SHA-256 用 x86 的 SHA 指令，AES 的一轮合成一条 AES-NI 指令；CPU 不支持时走原来的路径。 | SHA-1 and SHA-256 use the x86 SHA instructions, and one AES round becomes one AES-NI instruction. CPUs without them keep the old path. |
| [`0010-heavy-integer`](0010-heavy-integer.patch) | 优化翻译器跨基本块转发寄存器，条件标志和进位直接用 x86 的，移位和位操作用 BMI 指令。 | The optimizing translator forwards registers across basic blocks, uses the x86 flags and carry directly, and uses BMI instructions for shifts and bit operations. |
| [`0020-saturating-shift-qc`](0020-saturating-shift-qc.patch) | 按寄存器移位的饱和指令（`SQSHL`、`UQRSHL` 等）补上饱和标志 FPSR.QC；优化翻译器支持这一族的向量移位，只有 64 位通道的饱和形式留在轻量翻译器。 | Saturating shifts by register (`SQSHL`, `UQRSHL` and so on) now set the saturation flag FPSR.QC. The optimizing translator supports the vector shifts of this family; only the saturating ones of 64-bit lanes stay in the lite translator. |
| [`0021-saturating-add-2d`](0021-saturating-add-2d.patch) | 两个 64 位通道的饱和加减（`SQADD`、`UQSUB` 等）不再退回解释器，64 位的饱和加减也会置 FPSR.QC。 | Saturating additions and subtractions of two 64-bit lanes (`SQADD`, `UQSUB` and so on) no longer fall back to the interpreter, and the 64-bit forms set FPSR.QC. |
| [`0024-multiply-without-accumulator`](0024-multiply-without-accumulator.patch) | `MUL`、`SMULL`、`UMULL` 不再多加一次零。 | `MUL`, `SMULL` and `UMULL` no longer add a zero. |
| [`0025-subp`](0025-subp.patch) | `SUBP`、`SUBPS`（不带标签的地址相减）直接翻译，不再退回解释器。 | `SUBP` and `SUBPS` (subtracting addresses without their tags) are translated instead of falling back to the interpreter. |
| [`0026-sha3-sha512`](0026-sha3-sha512.patch) | `EOR3`、`BCAX`、`RAX1`、`XAR` 和 `SHA512SU0`、`SHA512SU1` 直接翻译，不再退回解释器。 | `EOR3`, `BCAX`, `RAX1`, `XAR`, `SHA512SU0` and `SHA512SU1` are translated instead of falling back to the interpreter. |
| [`0051-ccmp-cold-path-layout`](0051-ccmp-cold-path-layout.patch) | 轻量翻译器把字符串比较循环里 `CCMP` 的冷路径移到循环外，常走的路径少跳转一次。 | The lite translator moves the cold path of `CCMP` out of certain string comparison loops, saving a jump on the common path. |
| [`0055-lite-scalar-clz`](0055-lite-scalar-clz.patch) | 宿主支持 `LZCNT` 时，轻量翻译器用它计算标量的前导零数。 | The lite translator uses `LZCNT` for scalar `CLZ` when the host supports it. |
| [`0062-lite-bmi2-register-shifts`](0062-lite-bmi2-register-shifts.patch) | 宿主支持 BMI2 时，轻量翻译器用三操作数指令翻译 `LSLV`、`LSRV` 和 `ASRV`。 | On hosts with BMI2, the lite translator uses three-operand shifts for `LSLV`, `LSRV` and `ASRV`. |
| [`0063-lite-ubfx-improve`](0063-lite-ubfx-improve.patch) | 宿主支持 BMI1 时，轻量翻译器可用 `BEXTR` 提取无符号位域。 | On hosts with BMI1, the lite translator can use `BEXTR` to extract unsigned bit fields. |
| [`0064-lite-bmi1-bic`](0064-lite-bmi1-bic.patch) | 宿主支持 BMI1 时，轻量翻译器可用 `ANDN` 翻译 `BIC` 和 `BICS`。 | On hosts with BMI1, the lite translator can use `ANDN` for `BIC` and `BICS`. |
| [`0065-lite-scaled-extended-add`](0065-lite-scaled-extended-add.patch) | 轻量翻译器用 `LEA` 把部分扩展寄存器 `ADD` 的移位和加法合成一条指令。 | The lite translator uses one `LEA` for the shift and addition in eligible extended-register `ADD` instructions. |
| [`0081-lite-register-logical`](0081-lite-register-logical.patch) | 轻量翻译器用 `TEST` 翻译寄存器 `TST`，并让逻辑运算复用移位或取反的临时寄存器。 | The lite translator emits TEST for register TST and reuses shift or inversion scratch registers for logical operations. |
| [`0087-vector-abs-and-products`](0087-vector-abs-and-products.patch) | 缩短向量整数绝对值与扩宽乘加的转译序列。 | Use shorter sequences for vector integer absolute value and widening multiply-accumulate. |
| [`0088-fuse-byte-products`](0088-fuse-byte-products.patch) | 字节扩宽乘法后原地成对求和时，若中间乘积无人读取，可合并为一条乘加指令。 | Fuse byte widening multiplies and in-place pairwise sums when no intervening operation observes the products. |
| [`0089-table-selectors`](0089-table-selectors.patch) | 用饱和加法和字节重排处理向量查表，减少越界判断。 | Use saturating addition and byte shuffles to reduce bounds checks in vector table lookups. |
| [`0090-lite-fma-operands`](0090-lite-fma-operands.patch) | 轻量转译器直接读取单精度向量乘加的操作数，保留特殊值和舍入检查。 | Fold operand loads into single-precision vector FMAs and broadcasts while preserving exceptional-result checks. |
| [`0091-share-byte-multipliers`](0091-share-byte-multipliers.patch) | 相邻字节乘法共用扩宽后的乘数，临时乘积被覆盖时可跨寄存器合并求和。 | Reuse widened byte multipliers and fuse pairwise sums into a different register when the product is overwritten. |
| [`0101-narrow-pairwise`](0101-narrow-pairwise.patch) | 用移位和打包计算相邻字节之和，以及相邻字节或半字的最大、最小值。两个来源相同时只计算一次。 | Use shifts and packing for pairwise byte sums and byte or halfword minima and maxima. Fold identical inputs only once. |
| [`0102-unsigned-vector-compare`](0102-unsigned-vector-compare.patch) | 用无符号最小值和相等比较翻译向量 `CMHS` 和 `CMHI`。宿主没有对应位宽的无符号最小值指令时保留原路径。 | Lower vector `CMHS` and `CMHI` with unsigned minimum and equality. Keep the previous path if the host has no unsigned minimum instruction for that lane width. |
| [`0111-unsigned-high-lanes`](0111-unsigned-high-lanes.patch) | 加快 ARM64 无符号向量高半区的扩宽加减和左移。 | Unpack the high lanes directly for unsigned ARM64 widening adds, subtracts and shifts. |
| [`0112-packed-rounded-averages`](0112-packed-rounded-averages.patch) | 用单条打包平均指令计算 ARM64 无符号字节和半字的向上舍入平均值。 | Use packed averages for ARM64 unsigned rounding halving adds on byte and halfword lanes. |
| [`0113-signed-halfword-lane-products`](0113-signed-halfword-lane-products.patch) | 用成对乘加加快 ARM64 有符号半字按元素扩宽乘法、乘加和乘减。 | Use paired products for signed ARM64 widening halfword multiplies by element, including adds and subtracts. |
| [`0114-clear-vector-lanes`](0114-clear-vector-lanes.patch) | 向 ARM64 向量中的 32 位或 64 位元素写零时，直接清空该元素。 | Clear a 32-bit or 64-bit ARM64 vector lane directly on inserts from the zero register. |
| [`0115-vex-byte-windows`](0115-vex-byte-windows.patch) | 在支持 AVX 的宿主上复用 ARM64 向量提取指令的两个输入。 | Keep both inputs of 128-bit ARM64 EXT instructions available on AVX hosts. |
| [`0127-round-saturating-multiply`](0127-round-saturating-multiply.patch) | SQRDMLAH 和 SQRDMLSH 先累加或减去完整乘积，再舍入、饱和，并按最终结果设置 QC。 | For SQRDMLAH and SQRDMLSH, add or subtract the full product before rounding and saturating. Set QC only on final saturation. |

## 内存访问和屏障 / Memory access and barriers

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0007-memory-operands`](0007-memory-operands.patch) | LDP/STP 的偏移直接写进内存操作数；轻量翻译器的浮点和向量内存访问出错时，交给应用自己的信号处理。 | LDP/STP offsets go straight into the memory operand. A fault in a floating-point or vector access of the lite translator now reaches the app's own signal handler. |
| [`0008-cheaper-barriers`](0008-cheaper-barriers.patch) | STLR、DMB ISH、DMB NSH 用带锁指令代替 MFENCE，其他屏障不变。属性 `berberis.mfence_barriers=1` 可以退回 MFENCE。 | STLR, DMB ISH and DMB NSH use a locked instruction instead of MFENCE. Other barriers are unchanged. The property `berberis.mfence_barriers=1` goes back to MFENCE. |
| [`0014-store-barriers`](0014-store-barriers.patch) | 只管写的屏障和 STLR 补上 SFENCE，写到显卡驱动映射的内存时顺序也有保证。 | Store-only barriers and STLR now include an SFENCE, which also orders writes to memory mapped by the graphics driver. |
| [`0023-pair-address-mask`](0023-pair-address-mask.patch) | 优化翻译器翻译 LDP/STP 时只去一次地址标签。 | The optimizing translator removes the address tag of LDP/STP only once. |
| [`0038-deferred-stlr-fence`](0038-deferred-stlr-fence.patch) | STLR 后面的全屏障推迟到真正需要时才执行，解锁这类操作更快。 | The full fence behind STLR waits until something needs it, which makes unlocking and the like faster. |
| [`0039-address-tag-checks`](0039-address-tag-checks.patch) | 优化翻译器先检查地址带不带标签，不带就不再逐次清掉高位；遇到带标签的地址，重新翻译那段代码。 | The optimizing translator checks once whether addresses carry tags instead of clearing the top byte each time. Code that meets a tagged address is translated again. |
| [`0045-address-bounds-carry`](0045-address-bounds-carry.patch) | 修正优化翻译器推算地址范围时漏算的进位，避免漏掉地址标签检查。 | Counts a carry the optimizing translator missed when it works out how large an address can be, so that no check for address tags is left out. |
| [`0056-lite-redundant-pcrel`](0056-lite-redundant-pcrel.patch) | `ADR` 或 `ADRP` 算出的地址已在目标寄存器里时，轻量翻译器省去重复写入。 | The lite translator skips redundant writes when the destination already holds the address computed by `ADR` or `ADRP`. |
| [`0057-lite-adjacent-qpair-forward`](0057-lite-adjacent-qpair-forward.patch) | 成对加载两个 128 位向量后立即按原顺序存储时，轻量翻译器可直接复用宿主寄存器里的值。 | When a pair of 128-bit vectors is loaded and immediately stored in the same order, the lite translator can reuse the values in host registers. |
| [`0060-residence-byte-store-correctness`](0060-residence-byte-store-correctness.patch) | 进出生成的代码时，只写一个字节的 `residence` 标志，避免覆盖相邻的线程状态。 | Writes just one byte for the `residence` flag when entering or leaving generated code, preserving adjacent thread state. |
| [`0103-indexed-base`](0103-indexed-base.patch) | 优化翻译器可在多次索引访问间复用基址检查。检查失败或短循环末尾的基址下一轮就要重载时，仍清除完整地址的标签。 | Reuse a base check across indexed accesses. Mask the effective address after a failed check or at the tail of a short loop that reloads the pointer. |
| [`0105-atomic-store-aliases`](0105-atomic-store-aliases.patch) | ARM64 原子加、清位、异或和置位在丢弃旧值时用一条带锁的内存操作，保留内存顺序和故障恢复。 | Use one locked memory operation for ARM64 STADD, STCLR, STEOR and STSET, preserving ordering and fault recovery. |
| [`0118-integer-loop-leaf-operations`](0118-integer-loop-leaf-operations.patch) | 加快 ARM64 热点循环内使用整数常量、乘加和乘减的短函数。 | Inline short ARM64 loop callees that use integer constants, multiply-add and multiply-subtract. |
| [`0119-guarded-indirect-loop-leaves`](0119-guarded-indirect-loop-leaves.patch) | ARM64 热点循环反复间接调用同一短整数函数时校验目标并内联，目标变化时继续正常分派。 | Check a stable ARM64 indirect call at loop entry and recheck each iteration if the target can change. |
| [`0122-clear-exclusive`](0122-clear-exclusive.patch) | `CLREX` 清除当前线程的独占标记，重新独占读取前的独占写入会失败。 | Clear the thread's exclusive monitor on `CLREX` so an exclusive store fails until the next exclusive load. |
| [`0123-rcpc-offset`](0123-rcpc-offset.patch) | 整数 `LDAPUR*` 和 `STLUR*` 按有符号字节偏移读写，带符号加载按目标寄存器宽度扩展。 | Use signed byte offsets for integer `LDAPUR*` and `STLUR*` and sign-extend signed loads to the destination width. |

## 启动、翻译和优化 / Startup, translation and optimization

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0006-runtime-tiering`](0006-runtime-tiering.patch) | 很短的热点代码也交给优化翻译器，编译期间继续跑旧代码；优化翻译器编译更快，进程启动时少填约 96 MB 的跳转表；修复寄存器分配的一处崩溃。 | Very short hot code also goes to the optimizing translator, and the old code keeps running while it compiles. The optimizing translator compiles faster, and a process fills about 96 MB less of its jump tables at start. Fixes a crash in register allocation. |
| [`0018-peek-host-code`](0018-peek-host-code.patch) | 只查一个地址该跑哪段代码时，不再顺带给跳转表分配内存。 | Looking up which code to run for an address no longer allocates memory for the jump table on the way. |
| [`0027-constant-folding`](0027-constant-folding.patch) | 轻量翻译器把连续几条算常数的指令合成一次赋值；优化翻译器遇到目标固定的间接跳转时，直接跳过去。 | The lite translator turns a run of instructions that compute constants into one assignment. The optimizing translator jumps straight to the target of an indirect branch if it is constant. |
| [`0029-optimizer-thread`](0029-optimizer-thread.patch) | 热点代码交给一个后台线程优化，应用线程继续跑旧代码，不用停下来等。属性 `berberis.optimizer_thread=0` 可以关掉后台线程。 | A background thread optimizes hot code while the app's threads keep running the old code instead of waiting. The property `berberis.optimizer_thread=0` switches the background thread off. |
| [`0030-cheaper-lite-translation`](0030-cheaper-lite-translation.patch) | 轻量翻译器改用位掩码记录寄存器状态，翻译更快，生成的代码不变。 | The lite translator keeps its register state in bit masks and translates faster. The generated code is the same. |
| [`0031-cheaper-code-installation`](0031-cheaper-code-installation.patch) | 登记翻译好的代码时少分配内存、少触发缺页；每个进程启动时少填约 27 MB 的跳转表。 | Installing translated code takes less memory and fewer page faults, and each process fills about 27 MB less of its jump tables at start. |
| [`0032-parallel-translation`](0032-parallel-translation.patch) | 多个线程可以同时翻译，不再排队等同一把锁。 | Several threads can translate at the same time instead of queueing for one lock. |
| [`0033-cheaper-context-passes`](0033-cheaper-context-passes.patch) | 优化翻译器整理 ARM 寄存器读写的几步少走几遍代码，编译更快，生成的代码不变。 | The optimizing translator walks over the code less often to tidy up accesses to ARM registers, so it compiles faster. The generated code is the same. |
| [`0034-cheaper-backend-passes`](0034-cheaper-backend-passes.patch) | 优化翻译器后面几步只看可能要改的指令，编译更快，生成的代码不变。 | Later steps of the optimizing translator only visit instructions they may change, so it compiles faster. The generated code is the same. |
| [`0035-cheaper-code-emission`](0035-cheaper-code-emission.patch) | 写出机器码更快，转译库小约 10%。 | Machine code is written faster, and the translation library is about 10% smaller. |
| [`0036-cheaper-register-allocation`](0036-cheaper-register-allocation.patch) | 寄存器够用时走更快的分配方法，结果不变；修复向量通道复制到自身时可能出现的崩溃。 | A faster way to allocate registers when there are enough of them, with the same result. Fixes a possible crash when a vector lane is copied to itself. |
| [`0037-later-gear-up`](0037-later-gear-up.patch) | 代码跑满 8192 次才优化，原来是 1000 次，少做很多不划算的编译。 | Code is optimized after 8192 runs instead of 1000, which avoids many compilations that never pay off. |
| [`0044-code-in-execution-order`](0044-code-in-execution-order.patch) | 后台线程按执行顺序优化代码，依次运行的代码也依次存放，每帧醒来跑一次的线程不再变慢；翻译 10 秒后还在运行的代码，跑满 1024 次就优化。大批代码同时要优化时，应用线程不再停顿。 | The background thread optimizes code in the order it runs, so code that runs one after the other is stored that way, and threads that wake up once per frame are no longer slower. Code that still runs 10 seconds after its translation is optimized after 1024 runs. The app's threads no longer pause when a lot of code gets hot at once. |
| [`0048-adaptive-polymorphic-blr`](0048-adaptive-polymorphic-blr.patch) | `BLR` 反复调用两个不同目标时，优化翻译器为这两个目标生成快速跳转。 | When a `BLR` repeatedly calls two distinct targets, the optimizing translator emits fast branches for both. |
| [`0049-runtime-diagnostics`](0049-runtime-diagnostics.patch) | 用 `runtime-diagnostics` 打开 `JIT break`、客体库加载和解释器采样日志。 | The `runtime-diagnostics` flag enables `JIT break`, guest library loading and interpreter sample logs. |
| [`0066-longer-hot-regions`](0066-longer-hot-regions.patch) | 优化翻译器翻到一段代码的末尾时，接着翻译附近跑过的跳转目标，一次多跑几条指令再换下一段。 | At the end of a piece of code, the optimizing translator goes on at nearby jump targets that have run, so more instructions run before it hands over to the next piece. |
| [`0072-compact-lifetime`](0072-compact-lifetime.patch) | 缩小寄存器生存期记录，按实际使用顺序构造，避免预先写入全部预留空间。 | Keep register lifetimes compact and construct them on first use. |
| [`0073-address-history`](0073-address-history.patch) | 按段保存地址范围检查的历史，用快照与变更记录减少逐条复制。 | Record address bounds with segmented checkpoints and register changes. |
| [`0074-compact-recovery`](0074-compact-recovery.patch) | 分段存放故障恢复地址，密集时使用相对偏移，稀疏时保留完整地址。 | Store recovery points in chunks using local offsets with a full-width fallback. |
| [`0075-atomic-arena-slots`](0075-atomic-arena-slots.patch) | 用固定数量的原子槽交接空闲映射，消除并发复用链表节点时的竞争。 | Hand off free mappings in bounded atomic slots without racing on recycled links. |
| [`0076-arena-container-pool`](0076-arena-container-pool.patch) | 为容器复用可容纳完整请求的现有内存块，减少临时映射和释放。 | Reuse the existing arena pool for contiguous container storage that fits a full block. |
| [`0077-batch-code-fields`](0077-batch-code-fields.patch) | 合并机器码相邻字段写入，为重定位和本地跳转表预留起始空间。 | Emit adjacent instruction fields together and reserve initial relocation and jump storage. |
| [`0078-shadow-span`](0078-shadow-span.patch) | 成组检查连续页的执行权限，减少首次重建映射表时的重复读取。 | Scan adjacent executable page bits together while rebuilding memory mappings. |
| [`0079-compact-exits`](0079-compact-exits.patch) | 在可达范围内使用短跳转，缩小间接分派和故障恢复代码。 | Shorten bounded local branches in indirect dispatch and fault recovery code. |
| [`0080-benchmark-stop`](0080-benchmark-stop.patch) | 修正调用基准的停止位置，在预热和正式循环后校验寄存器。 | Keep the call benchmark stop distinct from its leaf and verify the iteration counts. |
| [`0092-single-target-blr`](0092-single-target-blr.patch) | 间接调用持续指向同一目标时，校验地址后可直接读取对应的转译缓存槽。 | Repeated single-target BLR calls can dispatch through a guarded translation cache slot. |
| [`0093-narrow-context-loads`](0093-narrow-context-loads.patch) | 读取通用寄存器后紧接原地扩展时，按实际位宽读取并扩展。 | Fold in-place extensions into narrow reads of ARM64 general register slots after allocation. |
| [`0094-simd-pair-sums`](0094-simd-pair-sums.patch) | 简化向量成对求和、清除高半部和窄化结果拼接。 | Simplify SIMD pairwise sums, zeroing of the high half and insertion of narrowed lanes. |
| [`0095-pack-narrow-shifts`](0095-pack-narrow-shifts.patch) | 用硬件饱和打包缩短右移窄化路径，保留非饱和截断语义。 | Use packed saturation after right shifts and preserve truncation for non-saturating narrows. |
| [`0096-packed-shift-qc`](0096-packed-shift-qc.patch) | 两层转译器对 16/32 位向量饱和右移窄化使用硬件打包，检查结果能否还原并累积 FPSR.QC。 | Pack shifted 16/32-bit vector lanes in both tiers and set sticky FPSR.QC when widening cannot recover the result. |
| [`0097-recovery-load-copy`](0097-recovery-load-copy.patch) | 加载成功后只需复制结果时，直接写入目标寄存器，保留原异常恢复路径。 | Retarget loads across single-entry continuations when the scratch is dead on all paths, including recovery. |
| [`0098-adjacent-register-copies`](0098-adjacent-register-copies.patch) | 消除相邻的重复及反向全宽复制，并识别会清除高位的 32 位写入。 | Eliminate adjacent duplicate and reverse full-register copies and recognize zero-extending 32-bit writes. |
| [`0099-live-out-context-reads`](0099-live-out-context-reads.patch) | 后续基本块还要使用寄存器值时，避免算术或比较指令重复读取同一上下文槽。 | Reuse context values needed by successor blocks instead of loading them again in arithmetic or comparisons. |
| [`0100-explicit-vector-moves`](0100-explicit-vector-moves.patch) | 支持 AVX 时，将紧邻向量运算的全宽寄存器复制合入运算，保留源操作数顺序。 | Fold adjacent full-width register moves into AVX operations without changing source order. |
| [`0082-short-lifetimes-and-copy-exports`](0082-short-lifetimes-and-copy-exports.patch) | 单个字内的短生存期只计算一次占用掩码，出口和只通向汇合点的块跳过复制列表导出。 | Reuse a single occupancy mask for short live ranges and skip copy exports at exits and before joins. |
| [`0085-guarded-return-dispatch`](0085-guarded-return-dispatch.patch) | 热点区域升级时采样链接寄存器，返回地址匹配时直接读取可更新的转译槽。 | Sample the link register at promotion and load the mutable dispatch slot directly on matching ARM64 returns. |
| [`0086-inline-integer-loop-leaves`](0086-inline-integer-loop-leaves.patch) | 将热点循环调用的邻近短整数函数一起编译，保留链接寄存器和循环信号检查。 | Inline nearby short integer leaf functions in hot loops, retaining the link register and backedge signal checks. |
| [`0107-reuse-translation-tracking`](0107-reuse-translation-tracking.patch) | 每个分区直接记录第一段翻译中的代码，其他并发任务仍用有序表。 | Each shard tracks its first in-flight translation inline and uses the ordered map for concurrent work. |
| [`0120-cancel-only-overlapping`](0120-cancel-only-overlapping.patch) | 应用不停修改某一页内存时，只作废真正用到被改代码的翻译，紧挨着的热代码不再反复重译、耗光代码区。代码区耗光后包装函数时写明原因再退出，不再跳到空地址。 | When an app keeps changing a page of memory, only translations that use the changed code are dropped, so hot code next to it is no longer translated over and over until code memory runs out. If it does run out, wrapping a function ends the process with a clear message instead of jumping to address 0. |
| [`0125-shared-slot-tests`](0125-shared-slot-tests.patch) | 多线程测试按完整地址读取转译状态，避免把相邻地址共用的入口误判为包装或转译失败。 | Resolve the exact guest address in concurrent cache tests when adjacent functions share a dispatch slot. |
| [`0108-lite-register-promotion`](0108-lite-register-promotion.patch) | 轻量翻译器在替换已有的寄存器映射时省去容量检查，指令结束时统一回收临时寄存器。 | The lite translator skips the capacity check when replacing an existing register mapping and reclaims temporaries at the end of each instruction. |
| [`0109-lite-mapped-read`](0109-lite-mapped-read.patch) | 轻量翻译器读取已有映射的通用寄存器时直接返回。只有缺少映射时才生成加载代码。 | Return mapped general registers immediately in the lite translator and emit loads only on a miss. |
| [`0110-lite-constant-prefix`](0110-lite-constant-prefix.patch) | 轻量翻译器只对立即数数据处理类指令尝试常量折叠，其他指令直接解码。 | Only try constant folding on data-processing immediate prefixes in the lite translator. |

## 更换代码和系统接口 / Replaced code and system interfaces

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0002-vk-layer-enumeration`](0002-vk-layer-enumeration.patch) | 系统在应用载入 libvulkan 之前就枚举它自带的 Vulkan 插件时，按正确的参数调用，不再当成 NativeActivity 入口。 | When the system enumerates an app's bundled Vulkan layer before the app loads libvulkan, call it with the right arguments instead of treating it as a NativeActivity entry point. |
| [`0009-jni-thread-lookup`](0009-jni-thread-lookup.patch) | 查当前线程和它的 JNIEnv 时不再做系统调用，也不再抢全局锁。 | Finding the current thread and its JNIEnv no longer takes system calls or a global lock. |
| [`0017-icache-clearing`](0017-icache-clearing.patch) | `IC IVAU`（清指令缓存）由轻量翻译器直接翻译，只取消可能受影响的翻译，不再打断其他线程。 | The lite translator translates `IC IVAU` (instruction cache clearing) itself and cancels only the translations it may affect, so other threads are no longer disturbed. |
| [`0046-new-code-over-old`](0046-new-code-over-old.patch) | 应用把新代码直接映射到旧代码的位置时，不再运行旧的翻译；信号处理函数把代码页改成可执行后，应用可以继续运行。 | When an app maps new code right over old code, the old translation no longer runs. If a signal handler makes a page executable, the app can go on. |
| [`0050-arm64-libc-byte-fast-paths`](0050-arm64-libc-byte-fast-paths.patch) | 简化 `memcmp` 的参数和返回值传递，内联符合条件的 16 字节 `memcpy`。 | Simplifies argument and result handling for `memcmp` and inlines eligible 16-byte `memcpy` calls. |
| [`0052-typed-void-direct-thunks`](0052-typed-void-direct-thunks.patch) | 按函数签名直接调用部分无返回值的宿主函数，ARM64 主机测试覆盖这些调用。 | Calls selected host functions returning `void` directly based on their signatures and tests them in the ARM64 host suite. |
| [`0053-arm64-libc-memset`](0053-arm64-libc-memset.patch) | 内联符合条件的 16 字节 `memset`。 | Inlines eligible 16-byte `memset` calls. |
| [`0054-proxy-symbol-index`](0054-proxy-symbol-index.patch) | 代理库中较大的有序符号表改用二分查找。 | Uses binary search for larger, sorted proxy library symbol tables. |
| [`0058-vulkan-stack-typed-thunks`](0058-vulkan-stack-typed-thunks.patch) | 直接调用部分 Vulkan 函数时，可通过宿主栈传递第 7、8 个参数。 | Direct calls to selected Vulkan functions can pass the seventh and eighth arguments on the host stack. |
| [`0059-direct-libc-return-thunks`](0059-direct-libc-return-thunks.patch) | 直接调用宿主的 `memcmp`、`memchr` 和 `strlen`，按各自的返回类型写回结果。 | Calls the host `memcmp`, `memchr` and `strlen` directly and writes back each result at the correct width. |
| [`0061-vulkan-direct-return-thunks`](0061-vulkan-direct-return-thunks.patch) | 直接调用部分返回 32 位结果的 Vulkan 函数。 | Calls selected Vulkan functions that return a 32-bit result directly. |
| [`0067-free-quarantine-stride`](0067-free-quarantine-stride.patch) | ARM64 应用释放内存时，按取号顺序相邻的槽位分布在不同缓存行，仍只保留 1024 块。 | Place slots for consecutive ARM64 free reservations on different cache lines while keeping the same 1024-slot quarantine. |
| [`0083-vulkan-typed-direct-calls`](0083-vulkan-typed-direct-calls.patch) | 签名已验证的 Vulkan 空返回值调用不再要求共享包装函数，允许直接传入只读描述符集句柄数组。 | Allow typed Vulkan void calls without a shared wrapper and pass read-only descriptor set handle arrays to eligible result calls. |
| [`0084-vulkan-short-command-dispatch`](0084-vulkan-short-command-dispatch.patch) | 已验证签名的短 Vulkan 命令通过设备或实例函数指针调用时也可直接转发。 | Forward short Vulkan commands with verified signatures directly through device and instance procedure addresses. |
| [`0106-file-metadata`](0106-file-metadata.patch) | ARM64 应用查询文件状态或打开文件时，只在当次调用中复用路径信息。 | Reuse path metadata within a single ARM64 file status or open call. |
| [`0132-pipe-and-ofd-locks`](0132-pipe-and-ofd-locks.patch) | 转换 ARM64 的 pipe2 标志，支持查询、设置和等待打开文件描述锁（OFD 锁）。 | Translate ARM64 pipe2 flags and support querying, setting and waiting for open file description locks. |
| [`0133-guest-syscall-buffers`](0133-guest-syscall-buffers.patch) | ARM64 应用向 openat、fstat、newfstatat 和 epoll_ctl 传入无效缓冲区时，返回系统调用错误。 | Return syscall errors for invalid ARM64 buffers passed to openat, fstat, newfstatat and epoll_ctl. |
| [`0124-epoll-ready-events`](0124-epoll-ready-events.patch) | ARM64 的 `epoll_pwait` 只转换实际返回的事件，保留缓冲区其余内容。 | Convert only the events returned by ARM64 `epoll_pwait`, leaving the rest of the buffer intact. |

## Vulkan 代理 / Vulkan proxy (`native_bridge_support/`)

| 补丁 / Patch | 作用 | What it does |
|---|---|---|
| [`0001-vulkan-submit-borrow`](native_bridge_support/0001-vulkan-submit-borrow.patch) | 提交队列时可直接读取符合条件的小型 `VkSubmitInfo` 数组。 | Queue submissions can read eligible small `VkSubmitInfo` arrays in place. |
| [`0002-vulkan-barrier-borrow`](native_bridge_support/0002-vulkan-barrier-borrow.patch) | 可直接读取符合条件的小型内存、缓冲区和图像屏障数组。 | Reads eligible small arrays of memory, buffer and image barriers in place. |
| [`0003-vulkan-descriptor-borrow`](native_bridge_support/0003-vulkan-descriptor-borrow.patch) | 更新描述符集时，可直接读取符合条件的小型写入和复制操作数组。 | Descriptor set updates can read eligible small arrays of writes and copies in place. |
| [`0004-vulkan-command-buffer-bookkeeping`](native_bridge_support/0004-vulkan-command-buffer-bookkeeping.patch) | 代理转换用不到命令缓冲区的继承信息时，省去相应的跟踪。 | Skips tracking command buffer inheritance when the generated converter cannot use it. |
| [`0005-vulkan-sync2-borrow`](native_bridge_support/0005-vulkan-sync2-borrow.patch) | 可直接读取符合条件的小型 Synchronization2 提交和屏障数组。 | Reads eligible small Synchronization2 submission and barrier arrays in place. |
