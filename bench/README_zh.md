# Benchmark

独立于 `test/` CTest 套件，在 CI 中由独立的 `benchmark` 任务运行并执行性能红线门禁。

比较的是 **fakecc 编出来的二进制** 和 **gcc 编出来的二进制** 的运行时间（含 `selfhost` 用例下两个 `-O0` 编译器产物编译编译器自身的耗时），有自举产物时优先用 `v0/fakecc-1`。

```
bench/
├── run_bench.sh    # 入口，转给 measure.py
├── measure.py      # 计时与汇总
└── cases/
    ├── sieve.c     # 埃氏筛
    ├── matmul.c    # 整型矩阵乘
    ├── nbody.c     # 小 n-body（牛顿开方，不链 libm）
    ├── chacha.c    # ChaCha 风格 ARX
    ├── struct.c    # 嵌套结构体、按值传递、按值返回
    ├── switch.c    # 稠密 switch、稀疏 switch、case 范围
    ├── recur.c     # 递归快排
    ├── fptr.c      # 函数指针表
    ├── vararg.c    # va_list / va_arg
    ├── bitfield.c  # 位域
    ├── vla.c       # 变长数组
    ├── narrow.c    # char / short 提升
    ├── float.c     # float 循环依赖
    ├── pun.c       # union 重叠
    ├── string.c    # 手写拷贝、比较、哈希
    ├── cgoto.c     # 计算跳转
    ├── stencil.c   # 三维数组
    ├── logic.c     # 短路、三元、逗号
    ├── sret.c      # 多参数与结构体返回
    ├── i64.c       # 64 位乘除
    ├── init.c      # 指定初始化、复合字面量
    ├── stmt.c      # 语句表达式、typeof
    ├── vec.c       # 整型向量
    ├── i128.c      # __int128
    ├── complex.c   # _Complex float/double
    ├── bitops.c    # __builtin_clz/ctz/popcount/ffs/bswap
    ├── overflow.c  # __builtin_*_overflow
    ├── flex.c      # 柔性数组成员
    ├── tls.c       # __thread TLS
    ├── sync.c      # __sync_* 原子操作
    ├── align.c     # aligned/packed、_Alignof
    ├── ldouble.c   # long double（x87）
    ├── fl_cvar.c   # fakelua 风格 CVar 标签联合 / SET_* / boxes
    ├── fl_opcode.c # fakelua 解释器稠密 opcode switch
    ├── fl_table.c  # fakelua VarTable quick/hash/数组部分
    ├── fl_closure.c # fakelua VarClosure 间接调用 + upvalue
    ├── fl_spec.c   # fakelua 特化表 STRINGID switch / memcmp
    ├── opt_ccp.c # 条件常量传播
    ├── opt_forwprop.c # 向前传播
    ├── opt_sink.c # 代码下沉
    ├── opt_phiopt.c # SSA phi 优化
    ├── opt_store_motion.c # 循环不变存储外提
    ├── opt_mem2reg.c # mem2reg / SSA 提升
    ├── opt_gvn.c # GVN / CSE
    ├── opt_licm.c # 循环不变代码外提
    ├── opt_dce.c # 死代码消除
    ├── opt_copyprop.c # 复制传播
    ├── opt_strength.c # 强度削减
    ├── opt_ivsr.c # 归纳变量强度削减
    ├── opt_ifconv.c # if 转换
    ├── opt_thread.c # 跳转线程
    ├── opt_reassoc.c # 加法重结合
    ├── opt_sroa.c # SROA
    ├── opt_inline.c # 静态内联
    ├── opt_inline_called_once.c # 内联只被调用一次的较大静态函数
    ├── opt_unused_param_copy.c # 跳过未读取的传入参数的入口拷贝
    ├── opt_agg_ret_const.c # 聚合返回的常量低八字节直接写入 rax
    ├── opt_licm_pure_call.c # 循环不变纯函数调用外提 / 静态函数指针去虚化
    ├── opt_devirt_static_fp.c # 循环外经未写入的静态函数指针的调用去虚化
    ├── opt_agg_copy.c # 绕过经局部变量中转的聚合整块拷贝
    ├── opt_peephole.c # 窥孔优化
    ├── opt_cfg.c # CFG 简化
    ├── opt_dse.c # 死存储删除
    ├── opt_rotate.c # 循环旋转
    ├── opt_unroll.c # 循环展开
    ├── opt_constfold.c # 常量折叠
    ├── opt_slsr.c # 直线强度约减
    ├── opt_builtin_dce.c # 内建调用 DCE/CSE (popcount/clz)
    ├── opt_ipa_modref.c # IPA modref 跨纯调用载入转发
    ├── opt_jump_tables.c # 稠密 switch 跳转表
    ├── opt_fp_fold.c # FP 常量/指针载入折进 SSE 内存操作数
    ├── opt_fp_const_reuse.c # 支配 FP 常量复用
    ├── opt_funcse.c # 纯静态调用 CSE
    ├── opt_bit_tests.c # SELECT 位测试 (test $imm)
    ├── opt_tree_ch.c # 锁存比较融合 (header-copy 形状)
    ├── opt_pre.c # 载入 PRE（经典汇合菱形）
    └── opt_malloc_dce.c # malloc/free 消除为栈槽
```

```bash
# host fakecc（80 个微基准 + selfhost -O0 编译器自编译基准）
bash bench/run_bench.sh ./build/fakecc

# 开启红线门禁（-O0 几何平均 <= 1.15x，-O1/-O2 几何平均 <= 4.00x，selfhost -O0 <= 1.15x）
bash bench/run_bench.sh ./build/fakecc --gate

# 单独跑 selfhost -O0 编译器自编译基准并开启红线门禁
bash bench/run_bench.sh ./build/fakecc --only selfhost --gate

# 自举后的编译器
bash v0/stage2_check.sh
bash bench/run_bench.sh v0/fakecc-1
```

每个微基准 case 用 fakecc `-O0`/`-O1`/`-O2` 和 gcc `-O0`/`-O1`/`-O2` 各编一份，stdout 必须一致；`selfhost` 用例额外分别用 fakecc `-O0` 与 gcc `-O0` 编出两个编译器，对比两者编译整棵编译器源码树的 CPU 时间并校验产物字节级一致（`--no-selfhost` 可跳过）。传入 `--gate`（或 `--max-o0-geomean`、`--max-o1-geomean`、`--max-o2-geomean`、`--max-selfhost-o0`）时，超出性能红线直接判败。

计时对齐 [Google Benchmark](https://github.com/google/benchmark) 的重复试验，而不是固定 3 次墙钟：

- 用 `perf stat -e task-clock` 做比较。这是进程真正占着 CPU 的时间，和 Google Benchmark 用的 `CLOCK_PROCESS_CPUTIME_ID` 是同一类钟。这台内核的 `getrusage` 一跳 4 ms，比噪声还粗，所以不用它。墙钟取同一次 perf 的 elapsed（子进程自己的墙钟，不含 perf 启动）。两边被抢占的比例差出 15 个百分点才标 `sched`；两边一起被抢占时，比值用的是 task-clock，不受影响。
- 丢掉一次 warmup。它的 CPU 时间用来决定重复次数：凑满 `--min-time`（默认 0.5 s），至少 `--min-reps`（默认 5），不超过 `--max-reps`（默认 20）。`BENCH_RUNS=N` 则固定测 N 次。
- 同优化级别下 fakecc 和 gcc 交替跑。公布的比值是两边 CPU 中位数之比；旁边再给逐对比值的中位数。两个数差一截，说明机器在这一轮里漂了。
- 汇总是 mean、median、样本标准差（除以 n−1）和变异系数。变异系数超过 5% 标 `noisy`；中位数之比和逐对比值的中位数差超过 5% 标 `drift`；两边被抢占的比例差出 15 个百分点标 `sched`。

每个 case 会改自己的全局数据，所以不能在进程里把函数体再循环一遍（第二遍测到的是已经被填满的表）。重复的是整个进程，对应 `--benchmark_repetitions`。

## fakelua 风格 case

`fl_*` 一组从 [fakelua](https://github.com/esrrhs/fakelua) 的 JIT C 运行时头（`c_runtime_header.h`）和解释器 opcode 布局提炼而来，供日后把 fakecc 嵌进 fakelua 时压测相近控制流与数据结构：标签联合 `CVar`、稠密 opcode `switch`、表 quick/hash 路径、闭包间接调用、特化表 `STRINGID`/`memcmp` 分发。它们是自包含微基准，不链接 Lua 运行时。

## 运行结果

下面这张表是旧计时：丢掉一次 warmup，再取 3 次墙钟的中位数。新的 `measure.py` 换了钟和重复次数，不要和这张表直接比。

机器：本机 x86-64。编译器：`./build/fakecc`（host 构建）、`gcc (GCC) 16.2.0`。  
四份程序的 stdout 校验和与 gcc 完全一致。

32 位 ALU / 立即数 / 就地计算 / 调用参数直传 / `[base+index]` 之后（同一套 case，绝对时间受机器负载影响，看比值）：

| 程序 | fakecc -O0 | gcc -O0 | O0 比值 | fakecc -O1 | gcc -O1 | O1 比值 | gcc -O2 |
|---|---:|---:|---:|---:|---:|---:|---:|
| nbody | 479.3 ms | 316.5 ms | 1.51× | 443.1 ms | 183.4 ms | 2.42× | 185.9 ms |
| sieve | 246.7 ms | 193.1 ms | 1.28× | 240.1 ms | 50.4 ms | 4.76× | 43.1 ms |
| matmul | 646.1 ms | 589.9 ms | 1.10× | 752.8 ms | 109.9 ms | 6.85× | 50.3 ms |
| chacha | 453.0 ms | 347.9 ms | 1.30× | 526.0 ms | 60.2 ms | 8.74× | 64.3 ms |

几何平均：**-O0 约 1.29×，-O1 约 5.1×**（>1 表示 fakecc 编出来的二进制更慢）。  
最初同一套 case 是 **-O0 ~2.0×，-O1 ~7.1×**；栈寻址折叠 + `rol` 之后是 **-O0 ~1.5×**；32 位 ALU / 立即数之后是 **-O0 ~1.39×**。

## 分析结论

1. **正确性没有问题。** 四个 case 在 fakecc `-O0`/`-O1` 与 gcc `-O0`/`-O1`/`-O2` 下打印同一校验和，差距来自生成代码质量，不是算错。

2. **`-O0` 原先慢约一倍，主要不是“少做优化”，而是指令选择比 gcc -O0 啰嗦。** gcc `-O0` 也把标量放栈上、不内联，但每条访存是一条 `mov eax, [rbp-4]`。fakecc 则是 `IR_ADDR` + `IR_LOAD_PTR`：`lea -8(%rbp), %rsi; mov %rsi, %rcx; mov (%rcx), %edi`，每个局部量读写多两到三条指令。参数还要 push/pop 倒手再存栈。ChaCha 的 `rotl` 没有匹配成 `rol`，而是 shl+shr+or。这三件事叠在热循环里，几何平均就到了 ~2×。

3. **已经做的 `-O0` 指令选择（gcc `-O0` 也会做的那种，不是开优化）：**
   - 把 pinned alloca 的 `ADDR`+load/store 收成 `[rbp+off]`，多余的 `lea` 不再发射。
   - 标量参数直接 `mov %edi, [rbp+off]`，绕开 push/pop dance。
   - `(x<<n)|(x>>(W-n))` 降成 `IR_ROL`，编码成 `rol %cl, %eax`。
   - 宽度 4 走 32 位 ALU/比较/除法，`int` 用 `movl` 而不是每条后面跟 `movsxd`。
   - 常量操作数收成 `addl $1` / `and $7` / `sar $3`；结果尽量写在目标寄存器里。
   - 无冲突的寄存器参数直接 `mov` 进 `rdi`/`rsi`，不再每条 call 都 push/pop。
   - 全局数组 `g[i]` 收成 `movzb (%rax,%rcx)` / `movl (%rax,%rcx)`，pinned 局部数组收成 `[rbp+off+index]`。RA 把 GADDR 和下标的活区间拉到 load/store；不跟 `COPY`（指针 select / `SEXT` of const 那种 GEP）。
   收口后 `-O0` 几何平均大约 **2.0× → 1.29×**（筛法 1.67× → 1.28×，矩阵乘 1.10×）。

4. **`-O1` 才是真正的差距，而且按负载类型分得很开。**
   - **n-body（~2.4×）最接近 gcc。** 标量 `double` 循环，带牛顿迭代开方。gcc `-O1` 和 `-O2` 接近，说明这块 gcc 也没有吃到向量化。
   - **筛法 / 矩阵乘 / ChaCha（5–9×）是短板。** gcc `-O1` 已经接近 `-O2`，典型是自动向量化、循环展开和更强的寄存器分配。fakecc 目前只有 SSA 提升、常量折叠和 DCE，没有向量化、没有循环展开。`rol` 让 ChaCha 好一些，但远远不够。

5. **下一步若要收口 `-O1` 比值，优先整型循环：** 下标乘 2/4/8 收进 SIB scale、循环展开 / 向量化。标量浮点（n-body 这一类）不是最急的。剩余的 `-O0` 零头主要是 RA 多出来的 `mov` 中转、指针形参的 `p[i]` 还没走 `[base+index]`、以及 gcc 那种 `movzbl bits(%rax)` 绝对地址。
