#include "bench.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

#include "common.hpp"
#include "json.hpp"
#include "subprocess.hpp"

namespace shoremeter {

const char* benchEvidenceName(BenchEvidenceKind k) {
    switch (k) {
        case BenchEvidenceKind::Reading: return "R";
        case BenchEvidenceKind::Guard: return "G";
        case BenchEvidenceKind::BootMark: return "B";
        case BenchEvidenceKind::ZeroAck: return "Z";
        case BenchEvidenceKind::Missing: return "missing";
        case BenchEvidenceKind::Malformed: return "malformed";
    }
    return "unknown";
}

long long ClockModel::toRefMs(long long tick) const {
    // t_ref = offset + tick / clock_hz（毫秒）。
    double ms = double(offset_micros) / 1000.0 + double(tick) * 1000.0 / clock_hz / 1000.0;
    return static_cast<long long>(std::llround(ms));
}

long long ClockModel::toRefUncertaintyMs(long long tick) const {
    // 不确定度 = 合同给定基准不确定度 + 频率偏差在该刻度累积的误差，保守向上取整。
    double rate_err = double(tick) * std::fabs(100.0 - clock_hz) / clock_hz;
    double total = double(uncertainty_micros) / 1000.0 + rate_err;
    return static_cast<long long>(std::ceil(total));
}

bool loadBenchOps(const std::string& path, std::vector<BenchOperation>& ops,
                  std::vector<std::string>& errors) {
    std::vector<std::string> lines;
    if (!readLines(path, lines)) {
        errors.push_back("cannot open bench input: " + path);
        return false;
    }
    ops.clear();
    // 每通道独立维护上一刻度与会话内是否已有刻度：boot 重启时钟基线，
    // 重启后设备刻度允许低于重启前，单调性只在同一次上电会话内强制。
    std::map<int, long long> last_tick;
    std::map<int, bool> have_tick;
    std::map<int, bool> booted;
    long long line_no = 0;
    for (const std::string& raw : lines) {
        ++line_no;
        std::string line = trim(raw);
        if (line.empty()) continue;
        std::vector<std::string> f = split(line, ' ');
        if (f.size() != 4) {
            errors.push_back("line " + std::to_string(line_no) +
                             ": expected 4 space-separated fields");
            continue;
        }
        BenchOperation op;
        op.line_no = line_no;
        op.op = trim(f[0]);
        long long tick = 0, ch = 0, cur = 0;
        bool ok = parseInt(trim(f[1]), tick) && parseInt(trim(f[2]), ch) &&
                  parseInt(trim(f[3]), cur);
        if (!ok) {
            errors.push_back("line " + std::to_string(line_no) +
                             ": non-integer field");
            continue;
        }
        op.device_tick = tick;
        op.channel = static_cast<int>(ch);
        op.current_uamps = cur;

        if (op.op != "boot" && op.op != "zero" && op.op != "measure") {
            errors.push_back("line " + std::to_string(line_no) +
                             ": unknown operation '" + op.op + "'");
            continue;
        }
        if (op.channel < 0 || op.channel > 1) {
            errors.push_back("line " + std::to_string(line_no) +
                             ": channel must be 0 or 1");
            continue;
        }
        if (op.current_uamps < 0 || op.current_uamps > 50000) {
            errors.push_back("line " + std::to_string(line_no) +
                             ": current outside 0..50000 uA physical limit");
            continue;
        }
        if (op.op == "boot") {
            booted[op.channel] = true;
            last_tick[op.channel] = tick;
            have_tick[op.channel] = false;  // 新会话时钟基线重启
        } else {
            if (!booted[op.channel]) {
                errors.push_back("line " + std::to_string(line_no) +
                                 ": channel " + std::to_string(op.channel) +
                                 " used before boot in its session");
            } else if (have_tick[op.channel] && tick <= last_tick[op.channel]) {
                errors.push_back("line " + std::to_string(line_no) +
                                 ": non-monotonic device time on channel " +
                                 std::to_string(op.channel));
            }
            last_tick[op.channel] = tick;
            have_tick[op.channel] = true;
        }
        ops.push_back(op);
    }
    if (ops.empty()) errors.push_back("bench input has no operations");
    return errors.empty();
}

BenchRun replayBench(const std::string& bench_name, const std::string& elf_path,
                     const std::string& input_path, const ClockModel& clock,
                     int timeout_seconds) {
    BenchRun run;
    run.bench = bench_name;
    run.elf_path = elf_path;
    run.input_path = input_path;
    run.clock = clock;
    run.input_sha256 = Sha256::ofFile(input_path);
    run.elf_sha256 = Sha256::ofFile(elf_path);

    loadBenchOps(input_path, run.ops, run.input_errors);
    if (!run.input_errors.empty()) {
        // 操作流不合法时不执行 ELF：证据台账标记为不可用，交由上层拒绝。
        run.exec_ok = false;
        return run;
    }

    std::string input_bytes;
    {
        std::ostringstream ss;
        for (const auto& op : run.ops)
            ss << op.op << ' ' << op.device_tick << ' ' << op.channel << ' '
               << op.current_uamps << '\n';
        input_bytes = ss.str();
    }

    ProcessResult proc = runElfControlled(elf_path, input_bytes, 64u * 1024u * 1024u,
                                          timeout_seconds);
    run.exit_code = proc.exit_code;
    run.term_signal = proc.term_signal;
    run.exec_ok = proc.exec_ok;
    run.output_corrupt = proc.output_corrupt;
    run.timed_out = proc.timed_out;

    // 会话按每通道 boot 次数维护，输出与激励按位置对齐。
    std::map<int, long long> session_by_channel;
    size_t out_pos = 0;
    for (const BenchOperation& op : run.ops) {
        BenchEvidence e;
        e.channel = op.channel;
        e.truth_uamps = op.current_uamps;
        e.device_tick = op.device_tick;
        e.line_no = op.line_no;

        if (op.op == "boot") {
            session_by_channel[op.channel]++;
        }
        e.session = session_by_channel[op.channel];

        if (out_pos >= proc.stdout_lines.size()) {
            e.kind = BenchEvidenceKind::Missing;
            if (run.first_missing_seq == 0)
                run.first_missing_seq = static_cast<long long>(out_pos) + 1;
        } else {
            const std::string& line = proc.stdout_lines[out_pos++];
            e.raw_line = line;
            std::vector<std::string> f = split(line, ',');
            BenchReportLine rl;
            long long rl_channel = 0;
            bool parsed = f.size() == 5 && parseInt(trim(f[0]), rl.seq) &&
                          parseInt(trim(f[1]), rl.device_tick) &&
                          parseInt(trim(f[2]), rl_channel) &&
                          parseInt(trim(f[3]), rl.value_uamps) &&
                          trim(f[4]).size() == 1;
            if (!parsed) {
                e.kind = BenchEvidenceKind::Malformed;
            } else {
                rl.status = trim(f[4])[0];
                rl.channel = static_cast<int>(rl_channel);
                e.seq = rl.seq;
                e.value_uamps = rl.value_uamps;
                e.device_tick = rl.device_tick;
                // 位置对齐：回报必须对应同一操作的通道与设备时刻。
                // 通道各自独立计时且 boot 会重启时钟，故不做跨会话/跨通道
                // 的全局单调比较；会话内单调性已在操作加载阶段核查。
                if (rl.channel != op.channel ||
                    rl.device_tick != op.device_tick) {
                    run.timing_errors.push_back(
                        "output seq " + std::to_string(rl.seq) +
                        " does not match requested channel/tick");
                    e.kind = BenchEvidenceKind::Malformed;
                } else {
                    switch (rl.status) {
                        case 'R':
                            e.kind = BenchEvidenceKind::Reading;
                            e.tolerance_uamps = toleranceUa(op.current_uamps);
                            e.within_tolerance =
                                std::llabs(rl.value_uamps - op.current_uamps) <=
                                e.tolerance_uamps;
                            break;
                        case 'G': e.kind = BenchEvidenceKind::Guard; break;
                        case 'B': e.kind = BenchEvidenceKind::BootMark; break;
                        case 'Z': e.kind = BenchEvidenceKind::ZeroAck; break;
                        default: e.kind = BenchEvidenceKind::Malformed; break;
                    }
                }
            }
        }
        e.t_ref_ms = clock.toRefMs(e.device_tick);
        e.t_ref_uncert_ms = clock.toRefUncertaintyMs(e.device_tick);
        run.evidence.push_back(e);
    }
    if (out_pos < proc.stdout_lines.size()) run.output_corrupt = true;

    // 冷启会话标记：会话内出现过容差内 R 才视为已进入 settled；
    // 只有 G/B/Z 或仅有超差 R 的会话保持 cold，禁止把暖机读数当稳态证据。
    std::map<std::pair<int, long long>, bool> settled_seen;
    for (const BenchEvidence& e : run.evidence) {
        auto key = std::make_pair(e.channel, e.session);
        if (e.kind == BenchEvidenceKind::Reading && e.within_tolerance)
            settled_seen[key] = true;
    }
    for (BenchEvidence& e : run.evidence) {
        auto key = std::make_pair(e.channel, e.session);
        e.cold_session = !settled_seen[key];
    }
    return run;
}

std::vector<AcceptedInterval> loadAcceptedIntervals(const std::string& path,
                                                    std::string& error) {
    std::vector<std::string> lines;
    std::vector<AcceptedInterval> out;
    if (!readLines(path, lines)) {
        error = "cannot open " + path;
        return out;
    }
    bool header = true;
    for (const std::string& raw : lines) {
        std::string line = trim(raw);
        if (line.empty()) continue;
        if (header) { header = false; continue; }
        std::vector<std::string> f = split(line, ',');
        if (f.size() != 8) { error = "bad accepted_intervals row: " + line; return {}; }
        AcceptedInterval a;
        a.certificate = trim(f[0]);
        a.bench = trim(f[1]);
        a.channel = static_cast<int>(std::stoi(trim(f[2])));
        a.start_uamps = std::stoll(trim(f[3]));
        a.end_uamps = std::stoll(trim(f[4]));
        a.basis = trim(f[5]);
        a.end_deadline_ms = std::stoll(trim(f[6]));
        a.allow_narrowing = trim(f[7]) == "1";
        out.push_back(a);
    }
    return out;
}

std::vector<ProbeWindow> loadProbeWindows(const std::string& path,
                                          std::string& error) {
    std::vector<std::string> lines;
    std::vector<ProbeWindow> out;
    if (!readLines(path, lines)) {
        error = "cannot open " + path;
        return out;
    }
    bool header = true;
    for (const std::string& raw : lines) {
        std::string line = trim(raw);
        if (line.empty()) continue;
        if (header) { header = false; continue; }
        std::vector<std::string> f = split(line, ',');
        if (f.size() != 6) { error = "bad probe_windows row: " + line; return {}; }
        ProbeWindow p;
        p.probe = trim(f[0]);
        p.channel = static_cast<int>(std::stoi(trim(f[1])));
        p.available_samples = std::stoll(trim(f[2]));
        p.energy_budget = std::stoll(trim(f[3]));
        p.may_reboot = trim(f[4]) == "1";
        p.finish_by_ms = std::stoll(trim(f[5]));
        out.push_back(p);
    }
    return out;
}

ClockModel loadClock(const std::string& bench_contract_path,
                     const std::string& bench, std::string& error) {
    ClockModel c;
    c.bench = bench;
    std::vector<std::string> lines;
    if (!readLines(bench_contract_path, lines)) {
        error = "cannot open " + bench_contract_path;
        return c;
    }
    bool header = true;
    for (const std::string& raw : lines) {
        std::string line = trim(raw);
        if (line.empty()) continue;
        if (header) { header = false; continue; }
        std::vector<std::string> f = split(line, ',');
        if (f.size() != 5 || trim(f[0]) != bench) continue;
        c.clock_hz = std::stod(trim(f[1]));
        c.offset_micros = std::stoll(trim(f[2]));
        c.uncertainty_micros = std::stoll(trim(f[3]));
        return c;
    }
    error = "bench " + bench + " not found in clock contract";
    return c;
}

namespace {

// 把同一 (bench,channel) 的 R 证据压缩成连续真值段。
std::vector<std::pair<long long, long long>> goodRanges(
    const BenchRun& run, int channel,
    std::vector<std::string>& guard_notes,
    std::vector<std::string>& failure_notes) {
    std::vector<long long> good_truths;
    for (const BenchEvidence& e : run.evidence) {
        if (e.channel != channel) continue;
        if (e.kind == BenchEvidenceKind::Reading) {
            if (e.within_tolerance) {
                good_truths.push_back(e.truth_uamps);
            } else {
                failure_notes.push_back(
                    run.bench + " ch" + std::to_string(channel) + " seq" +
                    std::to_string(e.seq) + " truth=" +
                    std::to_string(e.truth_uamps) + "uA reading=" +
                    std::to_string(e.value_uamps) + "uA outside tolerance (session " +
                    std::to_string(e.session) + (e.cold_session ? ", cold)" : ")"));
            }
        } else if (e.kind == BenchEvidenceKind::Guard) {
            guard_notes.push_back(
                run.bench + " ch" + std::to_string(channel) + " seq" +
                std::to_string(e.seq) + " truth=" +
                std::to_string(e.truth_uamps) +
                "uA returned guard G: not numeric evidence (session " +
                std::to_string(e.session) + (e.cold_session ? ", cold)" : ")"));
        } else if (e.kind == BenchEvidenceKind::Missing ||
                   e.kind == BenchEvidenceKind::Malformed) {
            failure_notes.push_back(
                run.bench + " ch" + std::to_string(channel) + " seq" +
                std::to_string(e.seq) + " " + benchEvidenceName(e.kind) +
                ": evidence not obtained");
        }
    }
    std::sort(good_truths.begin(), good_truths.end());
    good_truths.erase(std::unique(good_truths.begin(), good_truths.end()),
                      good_truths.end());
    std::vector<std::pair<long long, long long>> ranges;
    for (long long t : good_truths) {
        if (!ranges.empty() && t <= ranges.back().second + 200)
            ranges.back().second = t;
        else
            ranges.emplace_back(t, t);
    }
    return ranges;
}

std::vector<std::pair<long long, long long>> intersectRanges(
    const std::vector<std::pair<long long, long long>>& a,
    const std::vector<std::pair<long long, long long>>& b) {
    std::vector<std::pair<long long, long long>> out;
    for (const auto& x : a) {
        for (const auto& y : b) {
            long long lo = std::max(x.first, y.first);
            long long hi = std::min(x.second, y.second);
            if (lo <= hi) out.emplace_back(lo, hi);
        }
    }
    return out;
}

bool containsRange(const std::vector<std::pair<long long, long long>>& ranges,
                   long long lo, long long hi) {
    for (const auto& r : ranges)
        if (r.first <= lo && r.second >= hi) return true;
    return false;
}

}  // namespace

CrossBenchReport evaluateCrossBench(const std::vector<BenchRun>& runs,
                                    const std::vector<AcceptedInterval>& accepted) {
    CrossBenchReport report;

    // 严格按 (bench, channel) 建账，禁止任何跨台/跨通道沿用。
    std::map<std::pair<std::string, int>, bool> keys;
    for (const auto& a : accepted) keys[{a.bench, a.channel}] = true;
    for (const auto& r : runs)
        for (const auto& e : r.evidence) keys[{r.bench, e.channel}] = true;

    for (const auto& key : keys) {
        const std::string& bench = key.first.first;
        int channel = key.first.second;
        BenchChannelVerdict v;
        v.bench = bench;
        v.channel = channel;

        const BenchRun* run = nullptr;
        for (const auto& r : runs)
            if (r.bench == bench) { run = &r; break; }

        for (const auto& a : accepted) {
            if (a.bench == bench && a.channel == channel) {
                v.prior = &a;  // 每个 (bench,channel) 至多一条凭证
                break;
            }
        }
        std::vector<std::pair<long long, long long>> observed;
        if (run) {
            observed = goodRanges(*run, channel, v.guard_notes, v.failure_notes);
            v.observed_good = observed;
        }

        if (v.prior) {
            std::pair<long long, long long> old{v.prior->start_uamps,
                                                v.prior->end_uamps};
            std::vector<std::pair<long long, long long>> old_vec{old};
            // 新证据只覆盖离散电流：共同核实 = 旧区间与已观测良好段的交集。
            std::vector<std::pair<long long, long long>> common =
                intersectRanges(old_vec, observed);
            if (common.empty()) {
                // 没有任何新证据落在旧区间内：旧声明保留，不得据本轮放行。
                v.prior_preserved = true;
                v.carry_on.clear();
            } else {
                v.carry_on = common;
                v.narrowed = !containsRange(common, old.first, old.second);
                if (!v.prior->allow_narrowing && v.narrowed) {
                    v.failure_notes.push_back(
                        bench + " ch" + std::to_string(channel) +
                        ": certificate " + v.prior->certificate +
                        " forbids narrowing; keep full prior interval under its "
                        "original basis, do not extend on new evidence");
                    v.carry_on = old_vec;
                    v.narrowed = false;
                }
            }
            // 晚到证据可能改变但当前未核实的部分。
            std::vector<std::pair<long long, long long>> rest;
            for (const auto& r : old_vec) {
                long long lo = r.first, hi = r.second;
                for (const auto& c : common) {
                    if (c.first > lo) rest.emplace_back(lo, c.first - 1);
                    lo = std::max(lo, c.second + 1);
                }
                if (lo <= hi) rest.emplace_back(lo, hi);
            }
            v.mutable_part = rest;
        } else {
            // 无旧凭证：只能报本轮直接核实的部分，不能借用另一台。
            v.carry_on = observed;
            v.prior_preserved = observed.empty();
        }
        report.verdicts.push_back(v);
    }

    // 两台对局部相同波形的回报可能相同，但换档过渡与暖机归零时长不同：
    // 显式声明范围按台分账，不跨台沿用。
    report.global_notes.push_back(
        "all ranges are kept per bench/channel; a range verified on one bench is "
        "never applied to the other without its own evidence");
    return report;
}

std::vector<AcquisitionChoice> planAcquisition(
    const std::vector<ProbeWindow>& windows, const CrossBenchReport& report) {
    std::vector<AcquisitionChoice> choices;
    for (const ProbeWindow& w : windows) {
        AcquisitionChoice c;
        c.probe = w.probe;
        c.arrangement = w.may_reboot ? "reboot" : "continue";
        c.feasible = true;

        // 窗口台账未写 bench：有凭证的通道按凭证台归属；无凭证通道
        // （observe_midrange 在 ch0）落到实际持有该通道证据的台架。
        const BenchChannelVerdict* v = nullptr;
        for (const auto& cand : report.verdicts)
            if (cand.channel == w.channel && cand.prior) { v = &cand; break; }
        if (!v)
            for (const auto& cand : report.verdicts)
                if (cand.channel == w.channel &&
                    cand.bench == (w.may_reboot ? "b" : "a")) {
                    v = &cand;
                    break;
                }
        if (!v)
            for (const auto& cand : report.verdicts)
                if (cand.channel == w.channel) { v = &cand; break; }
        if (!v) {
            c.feasible = false;
            c.consequences.push_back("no bench verdict for channel " +
                                     std::to_string(w.channel));
            choices.push_back(c);
            continue;
        }
        c.consequences.push_back(
            "applies to bench " + v->bench + " channel " +
            std::to_string(w.channel) + " (samples<=" +
            std::to_string(w.available_samples) + " energy<=" +
            std::to_string(w.energy_budget) +
            " finish_by=" + std::to_string(w.finish_by_ms) + "ms)");
        if (w.may_reboot) {
            c.consequences.push_back(
                "reboot resets the session: cold-start guard (G) period is re-entered, "
                "warmup zeroing must be re-evidenced; settled evidence from the prior "
                "session cannot be carried over");
            c.consequences.push_back(
                "a fresh powerup basis can re-verify boundary currents that were only "
                "observed cold, but cannot extend any range until tolerance passes");
        } else {
            c.consequences.push_back(
                "continue keeps the current powerup session: settled evidence stays "
                "valid, but cold-only boundary currents remain unproven because no new "
                "boot occurs");
        }
        c.ranges_it_can_change = v->mutable_part;
        if (c.ranges_it_can_change.empty())
            c.consequences.push_back(
                "no currently mutable interval part for this channel; this arrangement "
                "cannot change any declared range");
        choices.push_back(c);
    }
    return choices;
}

namespace {

JsonValue benchEvidenceToJson(const BenchEvidence& e) {
    JsonValue o = JsonValue::makeObject();
    o.set("record", JsonValue::makeString("bench_evidence"));
    o.set("seq", JsonValue::makeNumber(static_cast<double>(e.seq)));
    o.set("device_tick", JsonValue::makeNumber(static_cast<double>(e.device_tick)));
    o.set("channel", JsonValue::makeNumber(e.channel));
    o.set("truth_uamps", JsonValue::makeNumber(static_cast<double>(e.truth_uamps)));
    o.set("value_uamps", JsonValue::makeNumber(static_cast<double>(e.value_uamps)));
    o.set("kind", JsonValue::makeString(benchEvidenceName(e.kind)));
    o.set("within_tolerance", JsonValue::makeBool(e.within_tolerance));
    o.set("tolerance_uamps", JsonValue::makeNumber(static_cast<double>(e.tolerance_uamps)));
    o.set("session", JsonValue::makeNumber(static_cast<double>(e.session)));
    o.set("cold_session", JsonValue::makeBool(e.cold_session));
    o.set("t_ref_ms", JsonValue::makeNumber(static_cast<double>(e.t_ref_ms)));
    o.set("t_ref_uncert_ms",
          JsonValue::makeNumber(static_cast<double>(e.t_ref_uncert_ms)));
    o.set("line_no", JsonValue::makeNumber(static_cast<double>(e.line_no)));
    o.set("raw_line", JsonValue::makeString(e.raw_line));
    return o;
}

bool benchEvidenceFromJson(const JsonValue& v, BenchEvidence& e) {
    if (!v.get("record") || v.get("record")->asString() != "bench_evidence")
        return false;
    e.seq = v.get("seq")->asInt();
    e.device_tick = v.get("device_tick")->asInt();
    e.channel = static_cast<int>(v.get("channel")->asInt());
    e.truth_uamps = v.get("truth_uamps")->asInt();
    e.value_uamps = v.get("value_uamps")->asInt();
    std::string kind = v.get("kind")->asString();
    if (kind == "R") e.kind = BenchEvidenceKind::Reading;
    else if (kind == "G") e.kind = BenchEvidenceKind::Guard;
    else if (kind == "B") e.kind = BenchEvidenceKind::BootMark;
    else if (kind == "Z") e.kind = BenchEvidenceKind::ZeroAck;
    else if (kind == "malformed") e.kind = BenchEvidenceKind::Malformed;
    else e.kind = BenchEvidenceKind::Missing;
    e.within_tolerance = v.get("within_tolerance")->asBool();
    e.tolerance_uamps = v.get("tolerance_uamps")->asInt();
    e.session = v.get("session")->asInt();
    e.cold_session = v.get("cold_session")->asBool();
    e.t_ref_ms = v.get("t_ref_ms")->asInt();
    e.t_ref_uncert_ms = v.get("t_ref_uncert_ms")->asInt();
    e.line_no = v.get("line_no")->asInt();
    e.raw_line = v.get("raw_line")->asString();
    return true;
}

}  // namespace

std::string serializeBenchRun(const BenchRun& run) {
    std::ostringstream ss;
    JsonValue h = JsonValue::makeObject();
    h.set("record", JsonValue::makeString("bench_run_header"));
    h.set("schema", JsonValue::makeString("shoremeter-bench-v1"));
    h.set("bench", JsonValue::makeString(run.bench));
    h.set("input_path", JsonValue::makeString(run.input_path));
    h.set("elf_path", JsonValue::makeString(run.elf_path));
    h.set("input_sha256", JsonValue::makeString(run.input_sha256));
    h.set("elf_sha256", JsonValue::makeString(run.elf_sha256));
    h.set("clock_hz", JsonValue::makeNumber(run.clock.clock_hz));
    h.set("offset_micros", JsonValue::makeNumber(run.clock.offset_micros));
    h.set("uncertainty_micros",
          JsonValue::makeNumber(run.clock.uncertainty_micros));
    h.set("exit_code", JsonValue::makeNumber(run.exit_code));
    h.set("term_signal", JsonValue::makeNumber(run.term_signal));
    h.set("exec_ok", JsonValue::makeBool(run.exec_ok));
    h.set("output_corrupt", JsonValue::makeBool(run.output_corrupt));
    h.set("timed_out", JsonValue::makeBool(run.timed_out));
    h.set("first_missing_seq", JsonValue::makeNumber(run.first_missing_seq));
    JsonValue op_arr = JsonValue::makeArray();
    for (const auto& op : run.ops) {
        JsonValue o = JsonValue::makeObject();
        o.set("op", JsonValue::makeString(op.op));
        o.set("device_tick", JsonValue::makeNumber(op.device_tick));
        o.set("channel", JsonValue::makeNumber(op.channel));
        o.set("current_uamps", JsonValue::makeNumber(op.current_uamps));
        o.set("line_no", JsonValue::makeNumber(op.line_no));
        op_arr.array.push_back(std::move(o));
    }
    h.set("operations", op_arr);
    JsonValue errs = JsonValue::makeArray();
    for (const auto& s : run.input_errors) errs.array.push_back(JsonValue::makeString(s));
    for (const auto& s : run.timing_errors) errs.array.push_back(JsonValue::makeString(s));
    h.set("errors", errs);
    ss << jsonDump(h) << '\n';
    for (const auto& e : run.evidence) ss << jsonDump(benchEvidenceToJson(e)) << '\n';
    return ss.str();
}

bool saveBenchRun(const std::string& path, const BenchRun& run,
                  std::string& error) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        error = "cannot write bench record: " + path;
        return false;
    }
    f << serializeBenchRun(run);
    return static_cast<bool>(f);
}

bool loadBenchRun(const std::string& path, BenchRun& run, std::string& error) {
    run = BenchRun();
    std::string bytes;
    if (!readAll(path, bytes)) {
        error = "cannot read bench record: " + path;
        return false;
    }
    std::istringstream ss(bytes);
    std::string line;
    bool have_header = false;
    while (std::getline(ss, line)) {
        if (line.empty()) continue;
        JsonValue v;
        if (!jsonParse(line, v, error)) return false;
        const JsonValue* rec = v.get("record");
        if (!rec) {
            error = "record marker missing";
            return false;
        }
        if (rec->asString() == "bench_run_header") {
            have_header = true;
            run.bench = v.get("bench")->asString();
            run.input_path = v.get("input_path")->asString();
            run.elf_path = v.get("elf_path")->asString();
            run.input_sha256 = v.get("input_sha256")->asString();
            run.elf_sha256 = v.get("elf_sha256")->asString();
            run.clock.bench = run.bench;
            run.clock.clock_hz = v.get("clock_hz")->number;
            run.clock.offset_micros = v.get("offset_micros")->asInt();
            run.clock.uncertainty_micros = v.get("uncertainty_micros")->asInt();
            run.exit_code = v.get("exit_code")->asInt(-1);
            run.term_signal = v.get("term_signal")->asInt();
            run.exec_ok = v.get("exec_ok")->asBool();
            run.output_corrupt = v.get("output_corrupt")->asBool();
            run.timed_out = v.get("timed_out")->asBool();
            run.first_missing_seq = v.get("first_missing_seq")->asInt();
            if (const JsonValue* ops = v.get("operations")) {
                for (const auto& o : ops->array) {
                    BenchOperation op;
                    op.op = o.get("op")->asString();
                    op.device_tick = o.get("device_tick")->asInt();
                    op.channel = static_cast<int>(o.get("channel")->asInt());
                    op.current_uamps = o.get("current_uamps")->asInt();
                    op.line_no = o.get("line_no")->asInt();
                    run.ops.push_back(op);
                }
            }
        } else if (rec->asString() == "bench_evidence") {
            BenchEvidence e;
            if (!benchEvidenceFromJson(v, e)) {
                error = "bad bench evidence record";
                return false;
            }
            run.evidence.push_back(e);
        } else {
            error = "unknown bench record type: " + rec->asString();
            return false;
        }
    }
    if (!have_header) {
        error = "missing bench header";
        return false;
    }
    return true;
}

BenchRerunVerdict rerunBench(const BenchRun& saved, int timeout_seconds) {
    BenchRerunVerdict verdict;
    BenchRun again = replayBench(saved.bench, saved.elf_path, saved.input_path,
                                 saved.clock, timeout_seconds);
    verdict.hash_ok = again.input_sha256 == saved.input_sha256 &&
                      again.elf_sha256 == saved.elf_sha256;
    if (!verdict.hash_ok) {
        verdict.detail = "input or elf sha256 differs from saved bench record";
        return verdict;
    }
    if (again.evidence.size() != saved.evidence.size()) {
        verdict.detail = "bench evidence count differs";
        return verdict;
    }
    for (size_t i = 0; i < saved.evidence.size(); ++i) {
        const BenchEvidence& a = saved.evidence[i];
        const BenchEvidence& b = again.evidence[i];
        bool same = a.kind == b.kind && a.raw_line == b.raw_line &&
                    a.value_uamps == b.value_uamps &&
                    a.within_tolerance == b.within_tolerance &&
                    a.session == b.session && a.channel == b.channel;
        if (!same) verdict.mismatch_seq.push_back(a.seq);
    }
    verdict.identical = verdict.mismatch_seq.empty() &&
                        again.exit_code == saved.exit_code &&
                        again.term_signal == saved.term_signal;
    verdict.detail = verdict.identical
                         ? "all bench reports and statuses reproduced"
                         : "saved bench raw lines not reproduced identically";
    return verdict;
}

std::string renderBenchRun(const BenchRun& run) {
    std::ostringstream ss;
    ss << "bench " << run.bench << " input=" << run.input_path
       << " exit=" << run.exit_code << " signal=" << run.term_signal << '\n';
    ss << "clock hz=" << run.clock.clock_hz
       << " offset_us=" << run.clock.offset_micros
       << " uncertainty_us=" << run.clock.uncertainty_micros << '\n';
    for (const auto& e : run.evidence) {
        ss << "seq " << e.seq << " ch" << e.channel << " tick=" << e.device_tick
           << " tref=" << e.t_ref_ms << "+/-" << e.t_ref_uncert_ms
           << "ms truth=" << e.truth_uamps << "uA " << benchEvidenceName(e.kind);
        if (e.kind == BenchEvidenceKind::Reading) {
            ss << " value=" << e.value_uamps << "uA tol=" << e.tolerance_uamps
               << (e.within_tolerance ? " PASS" : " FAIL");
        }
        ss << " session=" << e.session << (e.cold_session ? " cold" : " settled")
           << " raw='" << e.raw_line << "'\n";
    }
    for (const auto& err : run.input_errors) ss << "INPUT ERROR: " << err << '\n';
    for (const auto& err : run.timing_errors) ss << "TIMING ERROR: " << err << '\n';
    return ss.str();
}

std::string renderCrossBench(const CrossBenchReport& report) {
    std::ostringstream ss;
    for (const auto& v : report.verdicts) {
        ss << "== bench " << v.bench << " channel " << v.channel << '\n';
        if (v.prior)
            ss << "prior certificate " << v.prior->certificate << " ["
               << v.prior->start_uamps << ", " << v.prior->end_uamps
               << "] uA basis=" << v.prior->basis
               << " deadline=" << v.prior->end_deadline_ms
               << "ms narrowing=" << (v.prior->allow_narrowing ? "allowed" : "forbidden")
               << '\n';
        ss << "observed good ranges:";
        for (auto r : v.observed_good) ss << " [" << r.first << "," << r.second << "]";
        ss << '\n';
        ss << "carry-on (mutually verified):";
        if (v.carry_on.empty()) ss << " none";
        for (auto r : v.carry_on) ss << " [" << r.first << "," << r.second << "]";
        ss << '\n';
        ss << "mutable by late evidence:";
        if (v.mutable_part.empty()) ss << " none";
        for (auto r : v.mutable_part) ss << " [" << r.first << "," << r.second << "]";
        ss << '\n';
        if (v.prior_preserved) ss << "prior declaration preserved; no new release\n";
        for (const auto& n : v.guard_notes) ss << "  guard: " << n << '\n';
        for (const auto& n : v.failure_notes) ss << "  fail: " << n << '\n';
    }
    for (const auto& n : report.global_notes) ss << "note: " << n << '\n';
    return ss.str();
}

std::string renderAcquisition(const std::vector<AcquisitionChoice>& choices) {
    std::ostringstream ss;
    for (const auto& c : choices) {
        ss << "probe " << c.probe << " arrangement=" << c.arrangement
           << (c.feasible ? " feasible" : " infeasible") << '\n';
        for (const auto& r : c.ranges_it_can_change)
            ss << "  can change [" << r.first << "," << r.second << "] uA\n";
        for (const auto& s : c.consequences) ss << "  - " << s << '\n';
    }
    return ss.str();
}

}  // namespace shoremeter
