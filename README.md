# 岸电低电流计量台的合成数据
devices/calibrator.elf 是为计量台离线回放编译的良性 Linux x86_64 样本，不连任何电气设备或外部服务。它从标准输入读取整数微安的采样，每行一笔，输出采样号、回报微安值及仪表回报类型。模块认同相同采样号的工单只在同一次上电内有效，开启新的进程代表重新上电。每笔采样时间为 10 毫秒。
cases/ascending.txt 和 cases/descending.txt 是两份合成波形。两份波形各包含重复经过的低电流平台，其中一份由高量程回到低量程。试验台同时给出额定测量误差，详见 meter-contract.md。
在具有 C++17 编译器、CMake 3.16、GDB 13 的 Linux x86_64 环境里可直接运行回放。先使用 CMake 构建 wave_check，向它传入任意一份波形文件可检查格式与样本数。在项目目录执行 gdb --batch -ex 'set disable-randomization off' -ex 'run < cases/ascending.txt' --args devices/calibrator.elf 可以离线回放升档输入，将波形换成 descending.txt 即可回放降档输入。
