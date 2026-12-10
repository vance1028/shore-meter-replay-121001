#include "declaration.hpp"

#include <algorithm>
#include <set>
#include <sstream>

namespace shoremeter {

const char* regimeName(Regime r) {
    switch (r) {
        case Regime::Cold: return "cold";
        case Regime::Warmup: return "warmup";
        case Regime::Settled: return "settled";
        case Regime::HighRange: return "highrange";
    }
    return "unknown";
}

const char* recheckStatusName(RecheckStatus s) {
    switch (s) {
        case RecheckStatus::Applicable: return "applicable";
        case RecheckStatus::NeedsMoreEvidence: return "needs_more_evidence";
        case RecheckStatus::Rejected: return "rejected";
    }
    return "unknown";
}

namespace {
constexpr long long HIGH_RANGE_THRESHOLD = 1000;  // >1000 uA 视为进入高量程
// 换档恢复判据：连续 N 笔“有效且在容差内”的低量程读数才宣告 settled。
// 这是按实际取证计数判定，不是按固定墙钟等待时间放行；
// 任何一笔超差或保护都会把计数清零，因此 settled 样本天然全部达标。
constexpr long long SETTLE_CONSECUTIVE_PASS = 2;
}  // namespace

std::vector<LabeledEvidence> labelRun(const ModuleRun& run) {
    std::vector<LabeledEvidence> out;
    out.reserve(run.evidence.size());

    long long prior_peak = 0;
    bool high_seen = false;
    // 回落后连续达标的恢复计数；规则来自实际观察，不使用固定等待时长。
    bool in_warmup = false;
    long long consecutive_pass = 0;

    for (size_t idx = 0; idx < run.evidence.size(); ++idx) {
        const ModuleEvidence& ev = run.evidence[idx];
        LabeledEvidence le;
        le.evidence_index = idx;
        le.prior_peak_uamps = prior_peak;

        if (ev.truth_uamps > HIGH_RANGE_THRESHOLD) {
            le.regime = Regime::HighRange;
            high_seen = true;
            in_warmup = false;
            consecutive_pass = 0;
        } else if (!high_seen) {
            le.regime = Regime::Cold;
        } else if (in_warmup) {
            // 过渡是否结束由“连续有效且在容差内”的证据决定。
            if (ev.kind == EvidenceKind::Measured && ev.within_tolerance) {
                ++consecutive_pass;
                if (consecutive_pass >= SETTLE_CONSECUTIVE_PASS) {
                    in_warmup = false;
                    le.regime = Regime::Settled;
                } else {
                    le.regime = Regime::Warmup;
                }
            } else {
                consecutive_pass = 0;
                le.regime = Regime::Warmup;
            }
        } else {
            le.regime = Regime::Settled;
        }

        // 高量程首次回落到低量程：进入换档过渡。
        if (high_seen && ev.truth_uamps <= HIGH_RANGE_THRESHOLD &&
            le.regime == Regime::Settled && !in_warmup) {
            // 上一笔在高量程，则本笔是回落首笔。
            if (!out.empty() &&
                run.evidence[out.back().evidence_index].truth_uamps >
                    HIGH_RANGE_THRESHOLD) {
                le.regime = Regime::Warmup;
                in_warmup = true;
                consecutive_pass = 0;
            }
        }

        prior_peak = std::max(prior_peak, ev.truth_uamps);
        out.push_back(le);
    }
    return out;
}

RunAssessment assessRun(const ModuleRun& run) {
    RunAssessment a;
    a.case_name = run.case_name;
    a.ended_normally = run.endedNormally();
    a.first_missing_index = run.first_missing_index;
    a.labeled = labelRun(run);

    for (const auto& le : a.labeled) {
        const ModuleEvidence& ev = run.evidence[le.evidence_index];
        auto key = std::make_pair(ev.truth_uamps, le.regime);
        LevelSummary& s = a.levels[key];
        s.truth_uamps = ev.truth_uamps;
        s.regime = le.regime;
        if (s.observations == 0) s.worst_abs_error = -1;
        s.sample_indexes.push_back(ev.index);

        switch (ev.kind) {
            case EvidenceKind::Measured:
                ++s.observations;
                ++s.measured;
                s.worst_abs_error = std::max(
                    s.worst_abs_error, std::llabs(ev.reported_uamps - ev.truth_uamps));
                if (ev.within_tolerance)
                    ++s.pass;
                else
                    ++s.fail;
                break;
            case EvidenceKind::ZeroProtected:
                ++s.observations;
                ++s.protected_zero;
                break;
            case EvidenceKind::Missing:
                ++s.missing;
                break;
            case EvidenceKind::Malformed:
                ++s.malformed;
                break;
        }
    }
    return a;
}

namespace {

struct AggregateLevel {
    long long truth = 0;
    Regime regime = Regime::Cold;
    long long measured = 0;
    long long pass = 0;
    long long fail = 0;
    long long protected_zero = 0;
    long long missing = 0;
    long long malformed = 0;
    std::set<std::string> source_cases;
    long long observing_runs = 0;
    // 逐轮判定：只有观测到该级别的每一轮都全部达标，级别才保留。
    long long fully_passing_runs = 0;
    long long failing_runs = 0;
    long long guard_only_runs = 0;
    long long incomplete_runs = 0;
};

}  // namespace

Declaration composeDeclaration(const std::vector<RunAssessment>& runs) {
    Declaration decl;
    std::map<std::pair<long long, Regime>, AggregateLevel> agg;
    std::set<std::pair<long long, Regime>> observed_keys;

    for (const RunAssessment& run : runs) {
        decl.source_runs.push_back(run.case_name);
        if (!run.ended_normally) decl.evidence_incomplete = true;
        for (const auto& kv : run.levels) {
            const LevelSummary& ls = kv.second;
            observed_keys.insert(kv.first);
            AggregateLevel& g = agg[kv.first];
            g.truth = ls.truth_uamps;
            g.regime = ls.regime;
            g.measured += ls.measured;
            g.pass += ls.pass;
            g.fail += ls.fail;
            g.protected_zero += ls.protected_zero;
            g.missing += ls.missing;
            g.malformed += ls.malformed;
            g.observing_runs += 1;
            g.source_cases.insert(run.case_name);
            // 该轮对该级别的独立判定。
            if (ls.malformed > 0 || ls.missing > 0)
                ++g.incomplete_runs;
            else if (ls.fail > 0)
                ++g.failing_runs;
            else if (ls.measured > 0 && ls.fullyWithinTolerance())
                ++g.fully_passing_runs;
            else if (ls.protected_zero > 0)
                ++g.guard_only_runs;
        }
    }

    // 每个 (真值,条件) 级别只有在所有观测到它的回放中全部达标才保留：
    // 两份相容解释若会给出不同可用区间，只保留两者均核实的共同范围，
    // 绝不按固定等待时间或合计多数放行。
    struct Kept {
        long long truth;
        Regime regime;
        AggregateLevel level;
    };
    std::vector<Kept> kept;
    for (const auto& kv : agg) {
        const AggregateLevel& g = kv.second;
        std::ostringstream why;
        if (g.malformed > 0) {
            why << kv.first.first << "uA/" << regimeName(kv.first.second)
                << ": malformed output present, not evidence";
            decl.excluded_reasons.push_back(why.str());
        } else if (g.missing > 0 || g.incomplete_runs > 0) {
            why << kv.first.first << "uA/" << regimeName(kv.first.second)
                << ": replay ended before evidence, interval unproven";
            decl.excluded_reasons.push_back(why.str());
        } else if (g.failing_runs > 0) {
            why << kv.first.first << "uA/" << regimeName(kv.first.second)
                << ": " << g.failing_runs << " run(s) contain reports outside "
                   "tolerance; common-verified range withheld";
            decl.excluded_reasons.push_back(why.str());
        } else if (g.fully_passing_runs == 0 ||
                   g.fully_passing_runs != g.observing_runs) {
            why << kv.first.first << "uA/" << regimeName(kv.first.second)
                << ": not verified in every observing run ("
                << g.fully_passing_runs << "/" << g.observing_runs
                << " fully passing); guard-only runs cannot release a range";
            decl.excluded_reasons.push_back(why.str());
        } else {
            kept.push_back(Kept{kv.first.first, kv.first.second, g});
        }
    }

    // 按条件分别合并连续真值为区间。
    std::map<Regime, std::vector<Kept>> by_regime;
    for (auto& k : kept) by_regime[k.regime].push_back(std::move(k));

    for (auto& rv : by_regime) {
        auto& vec = rv.second;
        std::sort(vec.begin(), vec.end(),
                  [](const Kept& a, const Kept& b) { return a.truth < b.truth; });
        size_t i = 0;
        while (i < vec.size()) {
            DeclaredInterval di;
            di.regimes.push_back(rv.first);
            di.condition = regimeName(rv.first);
            di.start_uamps = vec[i].truth;
            long long prev = vec[i].truth;
            size_t j = i;
            // 仅合并相邻已核实电流（夹具平台步长 100/200 uA）；
            // 超过 200 uA 的缺口意味着中间电流无证据，必须断开。
            while (j < vec.size() &&
                   (j == i || vec[j].truth - prev <= 200)) {
                const AggregateLevel& g = vec[j].level;
                di.end_uamps = vec[j].truth;
                di.evidence_points += g.pass;
                for (const auto& c : g.source_cases)
                    if (std::find(di.source_cases.begin(), di.source_cases.end(), c) ==
                        di.source_cases.end())
                        di.source_cases.push_back(c);
                prev = vec[j].truth;
                ++j;
            }
            decl.intervals.push_back(di);
            i = j;
        }
    }

    std::sort(decl.intervals.begin(), decl.intervals.end(),
              [](const DeclaredInterval& a, const DeclaredInterval& b) {
                  if (a.regimes.front() != b.regimes.front())
                      return a.regimes.front() < b.regimes.front();
                  return a.start_uamps < b.start_uamps;
              });
    return decl;
}

std::vector<DeclaredInterval> buildIntervals(const std::vector<RunAssessment>& runs) {
    Declaration d = composeDeclaration(runs);
    return d.intervals;
}

static const DeclaredInterval* findCovering(const Declaration& decl, long long truth,
                                            Regime regime) {
    const DeclaredInterval* best = nullptr;
    for (const auto& di : decl.intervals) {
        bool regime_match =
            std::find(di.regimes.begin(), di.regimes.end(), regime) != di.regimes.end();
        if (regime_match && truth >= di.start_uamps && truth <= di.end_uamps) {
            if (!best || di.start_uamps > best->start_uamps) best = &di;
        }
    }
    return best;
}

RecheckReport recheckAgainst(const ModuleRun& fresh, const Declaration& prior) {
    RecheckReport report;
    RunAssessment assessment = assessRun(fresh);

    bool verdict_changed = false;
    for (const auto& le : assessment.labeled) {
        const ModuleEvidence& ev = fresh.evidence[le.evidence_index];
        RecheckItem item;
        item.index = ev.index;
        item.t_ms = ev.t_ms;
        item.truth_uamps = ev.truth_uamps;
        item.reported_uamps = ev.reported_uamps;
        item.kind = ev.kind;
        item.regime = le.regime;

        const DeclaredInterval* cover =
            findCovering(prior, ev.truth_uamps, le.regime);
        item.inside_declared = cover != nullptr;

        switch (ev.kind) {
            case EvidenceKind::Measured:
                if (!ev.within_tolerance) {
                    item.status = RecheckStatus::Rejected;
                    item.reason = "measured value outside tolerance max(20uA,1%)";
                } else if (!item.inside_declared) {
                    item.status = RecheckStatus::NeedsMoreEvidence;
                    item.reason =
                        "in tolerance but no prior declared interval covers this "
                        "current/condition; boundary evidence missing";
                } else {
                    item.status = RecheckStatus::Applicable;
                    item.reason = "covered by declared interval " + cover->condition;
                }
                break;
            case EvidenceKind::ZeroProtected:
                item.status = RecheckStatus::NeedsMoreEvidence;
                item.reason =
                    "zero-protection report is not numeric evidence; continue capture";
                break;
            case EvidenceKind::Missing:
                item.status = RecheckStatus::NeedsMoreEvidence;
                item.reason = "module ended before this sample; evidence missing";
                break;
            case EvidenceKind::Malformed:
                item.status = RecheckStatus::Rejected;
                item.reason = "malformed module output cannot support a reading";
                break;
        }

        if (item.status != RecheckStatus::Applicable && !verdict_changed) {
            verdict_changed = true;
            report.first_change_index = item.index;
            report.first_change_reason = item.reason;
        }
        if (item.status == RecheckStatus::Applicable) ++report.applicable;
        if (item.status == RecheckStatus::NeedsMoreEvidence) ++report.needs_more;
        if (item.status == RecheckStatus::Rejected) ++report.rejected;
        report.items.push_back(item);
    }

    // 新回放未取得区间边界证据时，旧声明原样保留供核查。
    if (!fresh.endedNormally() || report.needs_more > 0) {
        report.preserved = prior.intervals;
    }
    return report;
}

std::string renderDeclaration(const Declaration& decl) {
    std::ostringstream ss;
    ss << "declaration source runs:";
    for (const auto& c : decl.source_runs) ss << ' ' << c;
    ss << '\n';
    if (decl.evidence_incomplete)
        ss << "WARNING: evidence incomplete (a replay ended early); unproven ranges "
              "are withheld\n";
    if (decl.intervals.empty()) {
        ss << "no interval can be declared from the available evidence\n";
    }
    for (const auto& di : decl.intervals) {
        ss << "DECLARED [" << di.start_uamps << ", " << di.end_uamps
           << "] uA condition=" << di.condition << " evidence_points="
           << di.evidence_points << " sources=";
        for (size_t i = 0; i < di.source_cases.size(); ++i)
            ss << (i ? "," : "") << di.source_cases[i];
        ss << '\n';
    }
    if (!decl.excluded_reasons.empty()) {
        ss << "withheld levels:\n";
        for (const auto& r : decl.excluded_reasons) ss << "  - " << r << '\n';
    }
    return ss.str();
}

std::string renderRecheck(const RecheckReport& report) {
    std::ostringstream ss;
    ss << "recheck: applicable=" << report.applicable
       << " needs_more_evidence=" << report.needs_more
       << " rejected=" << report.rejected << '\n';
    if (report.first_change_index > 0)
        ss << "first conclusion-changing observation: sample "
           << report.first_change_index << " (" << report.first_change_reason << ")\n";
    for (const auto& it : report.items) {
        ss << "sample " << it.index << " t=" << it.t_ms << "ms truth="
           << it.truth_uamps << "uA reported=" << it.reported_uamps << "uA "
           << evidenceKindName(it.kind) << " regime=" << regimeName(it.regime) << " -> "
           << recheckStatusName(it.status) << " // " << it.reason << '\n';
    }
    if (!report.preserved.empty()) {
        ss << "prior declaration preserved pending boundary evidence:\n";
        for (const auto& di : report.preserved)
            ss << "  [" << di.start_uamps << ", " << di.end_uamps << "] uA "
               << di.condition << '\n';
    }
    return ss.str();
}

}  // namespace shoremeter
