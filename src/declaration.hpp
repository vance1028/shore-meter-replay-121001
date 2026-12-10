#ifndef SHOREMETER_DECLARATION_HPP
#define SHOREMETER_DECLARATION_HPP

#include <map>
#include <string>
#include <vector>

#include "module_replay.hpp"

namespace shoremeter {

// 激励历程条件。标签全部由观察到的激励序列推出，不使用任何固定等待时间。
// cold      : 上电后尚未经历高量程（>1000 uA）激励
// warmup    : 高量程后回落（<=1000 uA）的过渡段，直至连续达标恢复
// settled   : 过渡恢复后或本就未受换档影响的稳态低量程
// highrange : 当前激励本身处于高量程（>1000 uA）
enum class Regime { Cold, Warmup, Settled, HighRange };
const char* regimeName(Regime r);

struct LabeledEvidence {
    size_t evidence_index = 0;   // 指向 ModuleRun::evidence 的下标，避免悬垂指针
    Regime regime = Regime::Cold;
    long long prior_peak_uamps = 0;  // 截至本样本曾出现的最高激励
};

// 给一次上电回放的每条证据打条件标签。
std::vector<LabeledEvidence> labelRun(const ModuleRun& run);

// 同一真值电流在一种条件下的汇总。绝不平均多个读数，只逐个核对。
struct LevelSummary {
    long long truth_uamps = 0;
    Regime regime = Regime::Cold;
    long long observations = 0;       // 取得回报的样本数
    long long measured = 0;
    long long protected_zero = 0;     // Z：不得当作测得零
    long long missing = 0;
    long long malformed = 0;
    long long pass = 0;
    long long fail = 0;
    long long worst_abs_error = -1;   // 仅统计 M
    std::vector<long long> sample_indexes;
    bool fullyWithinTolerance() const {
        return measured > 0 && fail == 0 && missing == 0 && malformed == 0;
    }
};

struct RunAssessment {
    std::string case_name;
    bool ended_normally = false;
    std::vector<LabeledEvidence> labeled;
    // 键：(真值, 条件)
    std::map<std::pair<long long, Regime>, LevelSummary> levels;
    long long first_missing_index = 0;
};

RunAssessment assessRun(const ModuleRun& run);

// 声明区间：闭区间 [start,end]，附适用条件与证据来源。
struct DeclaredInterval {
    long long start_uamps = 0;
    long long end_uamps = 0;
    std::string condition;            // 文字化条件，如 settled(descending->settled)
    std::vector<Regime> regimes;
    std::vector<std::string> source_cases;
    long long evidence_points = 0;
    bool narrowed_by_intersection = false;
};

// 把达标 (真值,条件) 组合并成连续区间，按条件分别输出。
std::vector<DeclaredInterval> buildIntervals(const std::vector<RunAssessment>& runs);

// 多轮回放的正式声明：
//  * 同一真值在多个波形/条件下出现时，只保留每一轮都达标的共同范围；
//  * 部分电流仅在特定上电/换档条件下达标时，条件随区间一并给出；
//  * 不平均读数；Z 不计入数值达标。
struct Declaration {
    std::vector<DeclaredInterval> intervals;
    std::vector<std::string> excluded_reasons;
    std::vector<std::string> source_runs;
    bool evidence_incomplete = false;  // 任一回放提前结束
};
Declaration composeDeclaration(const std::vector<RunAssessment>& runs);

// 安装方用新波形复查已声明区间时的逐样本结论。
enum class RecheckStatus {
    Applicable,       // 条件匹配且样本在容差内：可直接应用
    NeedsMoreEvidence,// 保护/缺失/区间无边界证据：需继续采集
    Rejected          // 有效 M 但超差：当前读数不得据此签发
};
const char* recheckStatusName(RecheckStatus s);

struct RecheckItem {
    long long index = 0;
    long long t_ms = 0;
    long long truth_uamps = 0;
    long long reported_uamps = 0;
    EvidenceKind kind = EvidenceKind::Missing;
    Regime regime = Regime::Cold;
    RecheckStatus status = RecheckStatus::NeedsMoreEvidence;
    bool inside_declared = false;
    std::string reason;
};

struct RecheckReport {
    std::vector<RecheckItem> items;
    long long first_change_index = 0;   // 首次改变总体结论的观测序号
    std::string first_change_reason;
    long long applicable = 0, needs_more = 0, rejected = 0;
    // 新区间边界证据缺失时保留的旧声明（原文区间+条件）。
    std::vector<DeclaredInterval> preserved;
};

RecheckReport recheckAgainst(const ModuleRun& fresh,
                             const Declaration& prior_declaration);

// 人类可读的报告（供计量员存档）。
std::string renderDeclaration(const Declaration& decl);
std::string renderRecheck(const RecheckReport& report);

}  // namespace shoremeter

#endif
