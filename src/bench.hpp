#ifndef SHOREMETER_BENCH_HPP
#define SHOREMETER_BENCH_HPP

#include <map>
#include <string>
#include <vector>

#include "module_replay.hpp"  // EvidenceKind 复用语义

namespace shoremeter {

struct BenchOperation {
    std::string op;          // boot | zero | measure
    long long device_tick = 0;
    int channel = 0;
    long long current_uamps = 0;
    long long line_no = 0;
};

struct BenchReportLine {
    long long seq = 0;
    long long device_tick = 0;
    int channel = 0;
    long long value_uamps = 0;
    char status = 0;         // R | G | B | Z
    long long line_no = 0;
};

// B(上电标记)/Z(归零确认)/G(通道保护) 均非数值证据；只有 R 是数值。
enum class BenchEvidenceKind { Reading, Guard, BootMark, ZeroAck, Missing, Malformed };
const char* benchEvidenceName(BenchEvidenceKind k);

struct BenchEvidence {
    long long seq = 0;
    long long device_tick = 0;
    int channel = 0;
    long long truth_uamps = 0;   // 对应激励
    long long value_uamps = 0;
    BenchEvidenceKind kind = BenchEvidenceKind::Missing;
    bool within_tolerance = false;
    long long tolerance_uamps = 0;
    long long session = 0;       // 上电会话号，从 0 起
    bool cold_session = false;   // 该会话是否为冷启（尚无 settled 证据）
    std::string raw_line;
    long long line_no = 0;
    long long t_ref_ms = 0;      // 换算到参考时钟后的毫秒（含不确定度区间）
    long long t_ref_uncert_ms = 0;
};

struct ClockModel {
    std::string bench;
    double clock_hz = 100.0;
    long long offset_micros = 0;
    long long uncertainty_micros = 0;

    // 设备刻度 -> 参考毫秒，同时给出保守不确定度（取整放大）。
    long long toRefMs(long long tick) const;
    long long toRefUncertaintyMs(long long tick) const;
};

struct BenchRun {
    std::string bench;
    std::string input_path;
    std::string elf_path;
    std::string input_sha256;
    std::string elf_sha256;
    ClockModel clock;
    std::vector<BenchOperation> ops;
    std::vector<BenchEvidence> evidence;
    std::vector<std::string> input_errors;   // 物理条件/波形合法性问题
    std::vector<std::string> timing_errors;
    int exit_code = -1;
    int term_signal = 0;
    bool exec_ok = false;
    bool output_corrupt = false;
    bool timed_out = false;
    long long first_missing_seq = 0;

    bool endedNormally() const {
        return term_signal == 0 && !timed_out && exec_ok && !output_corrupt &&
               exit_code == 0 && input_errors.empty() && timing_errors.empty();
    }
};

// 读取操作流并做允许波形/物理条件核查（通道、范围、时间单调、操作名）。
bool loadBenchOps(const std::string& path, std::vector<BenchOperation>& ops,
                  std::vector<std::string>& errors);

// 回放一个台架。
BenchRun replayBench(const std::string& bench_name, const std::string& elf_path,
                     const std::string& input_path, const ClockModel& clock,
                     int timeout_seconds = 60);

// 台架原始回放记录（JSONL），独立复核可凭它重得全部 R/G/B/Z 与状态。
std::string serializeBenchRun(const BenchRun& run);
bool saveBenchRun(const std::string& path, const BenchRun& run,
                  std::string& error);
bool loadBenchRun(const std::string& path, BenchRun& run, std::string& error);

// 用同一 ELF/输入重跑并与保存记录逐行比对。
struct BenchRerunVerdict {
    bool identical = false;
    bool hash_ok = false;
    std::vector<long long> mismatch_seq;
    std::string detail;
};
BenchRerunVerdict rerunBench(const BenchRun& saved, int timeout_seconds = 60);

// 已封存凭证（accepted_intervals.csv 一行）。
struct AcceptedInterval {
    std::string certificate;
    std::string bench;
    int channel = 0;
    long long start_uamps = 0;
    long long end_uamps = 0;
    std::string basis;            // powerup | settled
    long long end_deadline_ms = 0;
    bool allow_narrowing = true;
};

struct ProbeWindow {
    std::string probe;
    int channel = 0;
    long long available_samples = 0;
    long long energy_budget = 0;
    bool may_reboot = false;
    long long finish_by_ms = 0;
};

// 台架级声明结论（按 bench/channel 分账，禁止跨台沿用）。
struct BenchChannelVerdict {
    std::string bench;
    int channel = 0;
    const AcceptedInterval* prior = nullptr;
    // 本轮证据直接核实的区间（只取 R 且容差内的连续段）。
    std::vector<std::pair<long long, long long>> observed_good;
    std::vector<std::string> guard_notes;       // G 保护覆盖说明
    std::vector<std::string> failure_notes;     // R 超差/缺失说明
    // 可先继续的范围：旧凭证与新证据的共同核实部分。
    std::vector<std::pair<long long, long long>> carry_on;
    // 晚到证据在同一时序中能够改变的部分。
    std::vector<std::pair<long long, long long>> mutable_part;
    bool prior_preserved = false;
    bool narrowed = false;
};

struct CrossBenchReport {
    std::vector<BenchChannelVerdict> verdicts;
    std::vector<std::string> global_notes;
};

std::vector<AcceptedInterval> loadAcceptedIntervals(const std::string& path,
                                                    std::string& error);
std::vector<ProbeWindow> loadProbeWindows(const std::string& path, std::string& error);
ClockModel loadClock(const std::string& bench_contract_path,
                     const std::string& bench, std::string& error);

// 对两个台架的回放做分账核对。
CrossBenchReport evaluateCrossBench(
    const std::vector<BenchRun>& runs,
    const std::vector<AcceptedInterval>& accepted);

// 剩余采集窗口只能二选一时，给出两种安排的不同后果。
struct AcquisitionChoice {
    std::string probe;
    std::string arrangement;        // continue | reboot
    bool feasible = false;
    std::vector<std::string> consequences;
    std::vector<std::pair<long long, long long>> ranges_it_can_change;
};
std::vector<AcquisitionChoice> planAcquisition(
    const std::vector<ProbeWindow>& windows,
    const CrossBenchReport& report);

std::string renderCrossBench(const CrossBenchReport& report);
std::string renderAcquisition(const std::vector<AcquisitionChoice>& choices);
std::string renderBenchRun(const BenchRun& run);

}  // namespace shoremeter

#endif
