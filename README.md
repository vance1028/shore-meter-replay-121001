# 岸电低电流计量台的合成数据
devices/calibrator.elf 是为计量台离线回放编译的良性 Linux x86_64 样本，不连任何电气设备或外部服务。它从标准输入读取整数微安的采样，每行一笔，输出采样号、回报微安值及仪表回报类型。模块认同相同采样号的工单只在同一次上电内有效，开启新的进程代表重新上电。每笔采样时间为 10 毫秒。
cases/ascending.txt 和 cases/descending.txt 是两份合成波形。两份波形各包含重复经过的低电流平台，其中一份由高量程回到低量程。试验台同时给出额定测量误差，详见 meter-contract.md。
在具有 C++17 编译器、CMake 3.16、GDB 13 的 Linux x86_64 环境里可直接运行回放。先使用 CMake 构建 wave_check，向它传入任意一份波形文件可检查格式与样本数。在项目目录执行 gdb --batch -ex 'set disable-randomization off' -ex 'run < cases/ascending.txt' --args devices/calibrator.elf 可以离线回放升档输入，将波形换成 descending.txt 即可回放降档输入。

## 回放与量程声明工具（shoremeter）

`src/` 下的 C++17 工具把上述手工回放固化为可重复运行的离线流程，构建出
`shoremeter`（发布版）与 `shoremeter_asan`（AddressSanitizer+UBSan 复跑版）：

- 受控 fork/exec 运行样本 ELF，逐样本区分有效数值 M、零点保护 Z、未取得证据
  missing、损坏输出 malformed；模块提前结束时保留此前有效证据并标记其后未证实区间。
- 按 `max(20µA, 1%)` 逐样本核对、绝不平均读数；按上电/换档历程标注
  cold/warmup/settled/highrange，多波形只保留共同核实的交集声明。
- 双台架按 bench/channel 分账，仅 R 为数值证据，时钟各自换算；给出可先继续范围、
  晚到证据可改变部分，以及续测/重启两种采集安排的不同后果。
- 全部原始回报与 SHA-256 落盘为 JSONL，支持 `rerun` 从保存回放逐字复核。
- 一次 20,000 点全流程在 2 逻辑核、512 MiB RSS 限制下约 0.1 秒、峰值约 16 MiB。

命令、退出码、记录格式与 ASan 复跑注意事项见 [TOOLING.md](TOOLING.md)，
关键路径已纳入 CTest（`ctest`）。

cross_bench 提供两个同一产品系列的良性台架，均只读标准输入和写标准输出。输入为操作名、设备时刻、通道和微安，操作名可为 boot、zero、measure，设备时刻单位为本台刻度。输出为序号、原设备时刻、通道、整数微安和状态代码。R 是仪表数值，G 是该通道的保护回报，B 是上电标记，Z 是归零步骤确认。B/Z/G 不是数值证据。bench_contract.csv 为对照时钟与测量适用范围。accepted_intervals.csv 是本次来件已有凭证，probe_windows.csv 是一次联调可用的时间、能量与观察额度。两个可执行文件均为本地构建的普通计量夹具，仅需正常运行和调试，不涉及第三方目标。
