#ifndef SHOREMETER_SUBPROCESS_HPP
#define SHOREMETER_SUBPROCESS_HPP

#include <string>
#include <vector>

namespace shoremeter {

struct ProcessResult {
    std::vector<std::string> stdout_lines;
    std::vector<std::string> stderr_tail;  // 仅保留尾部，避免噪声撑爆记录
    int exit_code = -1;       // WEXITSTATUS；signaled 时为 -1
    int term_signal = 0;      // WTERMSIG；正常结束为 0
    bool exec_ok = false;     // 子进程 exec 是否成功
    bool timed_out = false;
    bool output_corrupt = false;  // 输出含无法解码字节/超长行

    bool endedNormally() const { return term_signal == 0 && !timed_out && exec_ok; }
};

// 受控执行本地 ELF：stdin 取 input_bytes，stdout 按行收集。
// 环境裁剪为最小集合，不继承调用方的 LD_PRELOAD 等变量。
// max_output_bytes 触顶后停止收集并标记 output_corrupt。
ProcessResult runElfControlled(const std::string& elf_path,
                               const std::string& input_bytes,
                               size_t max_output_bytes = 64u * 1024u * 1024u,
                               int timeout_seconds = 60);

}  // namespace shoremeter

#endif
