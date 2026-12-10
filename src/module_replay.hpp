#ifndef SHOREMETER_MODULE_REPLAY_HPP
#define SHOREMETER_MODULE_REPLAY_HPP

#include <cstdint>
#include <string>
#include <vector>

#include "subprocess.hpp"

namespace shoremeter {

// 单条激励样本（岸电低电流模块，每笔间隔 10 ms）。
struct StimulusSample {
    long long index = 0;       // 从 1 起的波形序号
    long long truth_uamps = 0; // 输入真值（微安）
    long long t_ms = 0;        // (index-1)*10
};

// 单条回报的证据分类。Z（零点保护）与缺失/损坏都不是数值证据。
enum class EvidenceKind {
    Measured,       // M：仪表有效数值
    ZeroProtected,  // Z：零点保护，输出 0 但不得当作测得零
    Missing,        // 模块提前结束，未取得任何回报
    Malformed       // 有输出行但无法解析/状态非法
};

struct ModuleEvidence {
    long long index = 0;
    long long t_ms = 0;
    long long truth_uamps = 0;
    long long reported_uamps = 0;  // 仅 Measured 有意义
    EvidenceKind kind = EvidenceKind::Missing;
    bool within_tolerance = false; // 仅 Measured 参与；按 max(20uA,1%) 核对
    long long tolerance_uamps = 0;
    std::string raw_line;          // 保存的原始回报行，复核可逐字重得
};

struct ModuleRun {
    std::string case_name;
    std::string wave_path;
    std::string elf_path;
    std::string wave_sha256;
    std::string elf_sha256;
    std::vector<StimulusSample> stimulus;
    std::vector<ModuleEvidence> evidence;
    int exit_code = -1;
    int term_signal = 0;
    bool timed_out = false;
    bool exec_ok = false;
    bool output_corrupt = false;
    std::vector<std::string> stderr_tail;
    long long first_missing_index = 0;  // 0 表示全部取得回报

    bool endedNormally() const {
        return term_signal == 0 && !timed_out && exec_ok && !output_corrupt &&
               exit_code == 0;
    }
    long long confirmedCount() const;
    long long measuredCount() const;
    long long protectedCount() const;
    long long missingCount() const;
};

// 校验并读取波形：每行一个 0..10000 的微安整数，非空。
bool loadWaveform(const std::string& path, std::vector<StimulusSample>& out,
                  std::string& error);

// 用指定 ELF 对波形做一次上电回放（新进程 = 重新上电）。
ModuleRun replayModule(const std::string& elf_path, const std::string& wave_path,
                       const std::string& case_name, int timeout_seconds = 60);

// 重放并与已保存记录逐行比对（独立复核入口）。
struct RerunVerdict {
    bool identical = false;
    bool hash_ok = false;
    std::vector<long long> mismatch_indexes;
    std::string detail;
};
RerunVerdict rerunModule(const ModuleRun& saved, int timeout_seconds = 60);

// 记录序列化（JSONL，每行一条证据 + 头部/尾部摘要行）。
std::string serializeRun(const ModuleRun& run);
bool deserializeRun(const std::string& jsonl, ModuleRun& run, std::string& error);
bool saveRun(const std::string& path, const ModuleRun& run, std::string& error);
bool loadRun(const std::string& path, ModuleRun& run, std::string& error);

const char* evidenceKindName(EvidenceKind k);

}  // namespace shoremeter

#endif
