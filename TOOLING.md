# 岸电低电流计量回放与量程声明工具（shoremeter）

本目录在原有夹具基础上新增 `src/`，构建出两个可执行文件：

- `shoremeter`：发布版回放/声明/复核工具。
- `shoremeter_asan`：同一份代码以 AddressSanitizer + UBSan 构建，用于保护零点、
  模块提前结束、损坏输出等路径的内存安全复跑。

构建：

```
cmake -S . -B build
cmake --build build -j2
```

## 设计底线（对应计量约定）

1. **证据三分**：模块回报 `M` 是有效数值，`Z` 是零点保护（不得当作测得零），
   模块未给出回报记为 missing，无法解析记为 malformed。后两者都不是数值证据。
2. **逐样本核对、绝不平均**：每条 `M` 单独按额定误差界限
   `max(20 µA, 真值的 1%)` 判定；同一输入的多个读数不会被平均成一条标定。
3. **条件随证据走，不用固定等待时间**：每条样本按实际激励历程标注
   `cold / warmup / settled / highrange`。换档后必须连续 2 笔有效且在容差内才
   从 warmup 转 settled；任一笔超差或保护即清零计数。判据是取证计数，不是墙钟时长。
4. **共同核实才声明**：同一 (电流, 条件) 级别只有在观测到它的**每一轮**回放中
   全部达标才保留；只要有一轮超差、保护独占或证据缺失，该级别就从声明中剔除。
   两份相容解释会给出不同区间时，只保留交集。
5. **台架/通道分账**：`R` 才是数值，`B/Z/G` 都不是。两个台架、两个通道各自建账，
   一个台架核实的范围不会沿用到另一台；时钟各有频率、偏移与不确定度，分别换算。
6. **可复跑**：所有原始回报行连同波形/ELF 的 SHA-256 落盘为 JSONL，复核者用同一
   波形可逐字重得被采用的回报值与状态。

## 命令

### 单模块

```
# 回放一次上电，落原始记录（JSONL）并打印逐样本证据
shoremeter replay-module <elf> <wave.txt> <case-name> <record.jsonl> [report.txt]

# 多波形共同声明；输入可以是波形，也可以是已保存的 .jsonl
shoremeter declare-module <elf> <wave...> --names a,b,... [--out decl.txt]

# 安装方用新波形复查已声明区间，三态结论：
#   applicable（可直接应用）/ needs_more_evidence（继续采集）/ rejected（不得签发）
# 并指出首次改变结论的观测序号；缺边界证据时原样保留旧声明
shoremeter recheck-module <elf> <fresh-wave.txt> <prior-record.jsonl> [report.txt]

# 独立复核：重跑同一 ELF+波形，逐行比对保存的原始回报与状态
shoremeter rerun-module <record.jsonl>
```

退出码：`0` 正常且证据完整；`2` 用法/输入非法；`3` 证据不完整或存在未证实区间；
`4` 复查出现 rejected；`5` 复核不一致。

### 双台架

```
shoremeter bench-replay <bench-a.elf> <bench-b.elf> <ops.txt> \
    <bench_contract.csv> <accepted_intervals.csv> <probe_windows.csv> <out-dir>
shoremeter bench-rerun <out-dir>/bench_a_record.jsonl
```

`out-dir` 自动创建，内含：

- `bench_a_record.jsonl` / `bench_b_record.jsonl`：两台原始回报（含 R/G/B/Z、
  会话号、冷启/稳态、参考时钟与不确定度、原始行），供 `bench-rerun` 独立复核；
- `cross_bench_report.txt`：分账结论，含每通道已观测良好段、可先继续范围
  （旧凭证与新证据的共同核实部分）、晚到证据在同一时序中可改变的部分；
- `acquisition_plan.txt`：剩余窗口只能二选一时，续测与重启各自的后果；
- `cross_bench_verdict.csv`：机器可读分账结论。

### 资源自检

```
taskset -c 0,1 prlimit --rss=$((512*1024*1024)) \
    shoremeter stress devices/calibrator.elf 20000
```

一次 20,000 点回放包含样本读取、取证、同轮测量选择与声明生成。实测在 2 逻辑核、
512 MiB RSS 限制下：墙钟约 0.1 秒、发布版峰值 RSS 约 16 MiB，远低于 30 秒/512 MiB
预算。

## ASan 复跑

保护零点与模块提前结束路径用 ASan 构建复跑（仓库自带正常波形即可覆盖保护零点；
提前结束可用自构造的自终止夹具验证，工具会把终止前的有效证据与之后的未证实区间
分开记录）：

```
ASAN_OPTIONS=handle_sigpipe=0 shoremeter_asan replay-module devices/calibrator.elf \
    cases/ascending.txt ascending /tmp/asc.jsonl
shoremeter_asan bench-replay ... <out-dir>
taskset -c 0,1 shoremeter_asan stress devices/calibrator.elf 20000
```

注意两点：

1. 把大量 stdout 用 `head` 等截断时，ASan 运行时会在已关闭管道上收到 SIGPIPE；
   复核脚本应重定向到文件而非截断管道，或设置 `handle_sigpipe=0`。
2. 在本仓库验证所用的 WSL2 内核上，clang-14 的**静态 ASan 运行时偶发在进入
   `main` 之前崩溃**（裸 SIGSEGV、无任何 ASan 报告）。判据：它在禁用 ASLR
   （`setarch -R`）后 100% 复现，而发布版与纯 UBSan 构建各跑数十次零失败、
   成功的 ASan 运行也从不报告内存错误——因此是运行时/内核的环境性问题，不是被测
   代码的内存缺陷。复核脚本对 ASan 目标做有限重试即可，成功运行的结果完全可信：

```
for i in $(seq 1 5); do
    shoremeter_asan replay-module <elf> <wave> <name> <record.jsonl> >/dev/null 2>&1 \
        && break
done
```

## 记录格式

JSONL，首行为 header（含 `schema`、文件 SHA-256、退出码/信号、样本数），其后每行
一条证据。模块记录 schema 为 `shoremeter-module-v1`，台架记录为
`shoremeter-bench-v1`。所有被采用的回报值、状态与原始行都可从记录独立重得。
