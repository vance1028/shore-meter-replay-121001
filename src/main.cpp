#include <csignal>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "bench.hpp"
#include "common.hpp"
#include "declaration.hpp"
#include "module_replay.hpp"

using namespace shoremeter;

namespace {

void usage() {
    std::cerr
        << "shoremeter — 岸电低电流模块离线回放与量程声明工具\n"
        << "用法:\n"
        << "  replay-module   <elf> <wave> <case-name> <record.jsonl> [report.txt]\n"
        << "  declare-module  <elf> <record-or-wave...> --names a,b,... [--out decl.txt]\n"
        << "  recheck-module  <elf> <fresh-wave> <prior-record.jsonl> [report.txt]\n"
        << "  rerun-module    <record.jsonl>\n"
        << "  bench-replay    <bench-a.elf> <bench-b.elf> <ops.txt> <contract.csv>\n"
        << "                  <accepted.csv> <windows.csv> <out-dir>\n"
        << "  bench-rerun     <bench_record.jsonl>\n"
        << "  stress          <elf> <n-samples> [--seed N]\n";
}

bool writeFile(const std::string& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << content;
    return static_cast<bool>(f);
}

// 参数既可能是波形（直接回放）也可能是已保存的 jsonl 记录。
bool loadOrReplay(const std::string& elf, const std::string& path,
                  const std::string& name, ModuleRun& run) {
    if (path.size() >= 6 && path.substr(path.size() - 6) == ".jsonl") {
        std::string err;
        if (!loadRun(path, run, err)) {
            std::cerr << "无法读取记录 " << path << ": " << err << '\n';
            return false;
        }
        return true;
    }
    run = replayModule(elf, path, name);
    return true;
}

int cmdReplayModule(const std::vector<std::string>& args) {
    if (args.size() < 4 || args.size() > 5) { usage(); return 2; }
    ModuleRun run = replayModule(args[0], args[1], args[2]);
    std::string err;
    if (!saveRun(args[3], run, err)) {
        std::cerr << err << '\n';
        return 2;
    }
    std::ostringstream rep;
    rep << "case=" << run.case_name << " wave=" << run.wave_path
        << " wave_sha256=" << run.wave_sha256 << " elf_sha256=" << run.elf_sha256
        << '\n';
    rep << "samples=" << run.stimulus.size() << " measured(M)=" << run.measuredCount()
        << " zero-protected(Z)=" << run.protectedCount()
        << " unconfirmed=" << run.missingCount()
        << " exit=" << run.exit_code << " signal=" << run.term_signal << '\n';
    if (run.first_missing_index)
        rep << "first missing evidence at sample " << run.first_missing_index
            << "；此前有效证据保留，其后区间未证实\n";
    for (const auto& e : run.evidence) {
        rep << "sample " << e.index << " t=" << e.t_ms << "ms truth="
            << e.truth_uamps << "uA";
        if (e.kind == EvidenceKind::Measured) {
            rep << " reported=" << e.reported_uamps << "uA M"
                << (e.within_tolerance ? " PASS" : " FAIL")
                << " tol=" << e.tolerance_uamps;
        } else if (e.kind == EvidenceKind::ZeroProtected) {
            rep << " Z zero-protection (not numeric evidence)";
        } else if (e.kind == EvidenceKind::Missing) {
            rep << " NO-EVIDENCE";
        } else {
            rep << " MALFORMED raw='" << e.raw_line << "'";
        }
        rep << '\n';
    }
    std::string text = rep.str();
    std::cout << text;
    if (args.size() == 5 && !writeFile(args[4], text)) {
        std::cerr << "无法写报告 " << args[4] << '\n';
        return 2;
    }
    return run.endedNormally() ? 0 : 3;
}

int cmdDeclareModule(const std::vector<std::string>& args) {
    std::string elf, out_path;
    std::vector<std::string> inputs, names;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--names" && i + 1 < args.size()) {
            names = split(args[++i], ',');
        } else if (args[i] == "--out" && i + 1 < args.size()) {
            out_path = args[++i];
        } else if (elf.empty()) {
            elf = args[i];
        } else {
            inputs.push_back(args[i]);
        }
    }
    if (inputs.empty() || (!names.empty() && names.size() != inputs.size())) {
        usage();
        return 2;
    }
    std::vector<RunAssessment> assessments;
    for (size_t i = 0; i < inputs.size(); ++i) {
        std::string name = names.empty() ? ("run" + std::to_string(i + 1)) : names[i];
        ModuleRun run;
        if (!loadOrReplay(elf, inputs[i], name, run)) return 2;
        assessments.push_back(assessRun(run));
    }
    Declaration decl = composeDeclaration(assessments);
    std::string text = renderDeclaration(decl);
    std::cout << text;
    if (!out_path.empty() && !writeFile(out_path, text)) {
        std::cerr << "无法写声明文件 " << out_path << '\n';
        return 2;
    }
    return decl.evidence_incomplete ? 3 : 0;
}

int cmdRecheckModule(const std::vector<std::string>& args) {
    if (args.size() < 3 || args.size() > 4) { usage(); return 2; }
    std::string err;
    ModuleRun prior_run;
    if (!loadRun(args[2], prior_run, err)) {
        std::cerr << err << '\n';
        return 2;
    }
    Declaration prior = composeDeclaration({assessRun(prior_run)});
    ModuleRun fresh = replayModule(args[0], args[1], "recheck");
    RecheckReport report = recheckAgainst(fresh, prior);
    std::string text = renderRecheck(report);
    std::cout << text;
    if (args.size() == 4 && !writeFile(args[3], text)) return 2;
    return report.rejected > 0 ? 4 : (report.needs_more > 0 ? 3 : 0);
}

int cmdRerunModule(const std::vector<std::string>& args) {
    if (args.size() != 1) { usage(); return 2; }
    std::string err;
    ModuleRun saved;
    if (!loadRun(args[0], saved, err)) {
        std::cerr << err << '\n';
        return 2;
    }
    RerunVerdict v = rerunModule(saved);
    std::cout << "hash_ok=" << (v.hash_ok ? "true" : "false")
              << " identical=" << (v.identical ? "true" : "false") << '\n'
              << v.detail << '\n';
    if (!v.mismatch_indexes.empty()) {
        std::cout << "mismatched sample indexes:";
        for (long long i : v.mismatch_indexes) std::cout << ' ' << i;
        std::cout << '\n';
    }
    return v.identical && v.hash_ok ? 0 : 5;
}

int cmdBenchReplay(const std::vector<std::string>& args) {
    if (args.size() != 7) { usage(); return 2; }
    const std::string &elf_a = args[0], &elf_b = args[1], &ops_path = args[2],
                      &contract = args[3], &accepted_path = args[4],
                      &windows_path = args[5], &out_dir = args[6];
    std::string err;
    ClockModel ca = loadClock(contract, "a", err);
    ClockModel cb = loadClock(contract, "b", err);
    if (!err.empty()) { std::cerr << err << '\n'; return 2; }

    BenchRun ra = replayBench("a", elf_a, ops_path, ca);
    BenchRun rb = replayBench("b", elf_b, ops_path, cb);
    if (!ra.input_errors.empty() || !rb.input_errors.empty()) {
        for (const auto& e : ra.input_errors)
            std::cerr << "bench a input rejected: " << e << '\n';
        for (const auto& e : rb.input_errors)
            std::cerr << "bench b input rejected: " << e << '\n';
        return 2;  // 非法波形/物理条件：不产生任何证据
    }
    auto accepted = loadAcceptedIntervals(accepted_path, err);
    auto windows = loadProbeWindows(windows_path, err);
    if (!err.empty()) { std::cerr << err << '\n'; return 2; }

    CrossBenchReport report = evaluateCrossBench({ra, rb}, accepted);
    auto choices = planAcquisition(windows, report);

    // 输出目录按需创建，且必须是新建/可写目录而非文件。
    if (!out_dir.empty()) {
        struct stat st {};
        if (::stat(out_dir.c_str(), &st) != 0) {
            if (::mkdir(out_dir.c_str(), 0755) != 0) {
                std::cerr << "无法创建输出目录 " << out_dir << '\n';
                return 2;
            }
        } else if (!S_ISDIR(st.st_mode)) {
            std::cerr << "输出路径不是目录: " << out_dir << '\n';
            return 2;
        }
    }

    std::string run_text = renderBenchRun(ra) + "\n" + renderBenchRun(rb);
    std::string cross_text = renderCrossBench(report);
    std::string acq_text = renderAcquisition(choices);
    std::cout << run_text << '\n' << cross_text << '\n' << acq_text;

    if (!writeFile(out_dir + "/bench_run.txt", run_text) ||
        !writeFile(out_dir + "/cross_bench_report.txt", cross_text) ||
        !writeFile(out_dir + "/acquisition_plan.txt", acq_text)) {
        std::cerr << "无法写出台架报告到 " << out_dir << '\n';
        return 2;
    }
    // 两台的原始 JSONL 记录：独立复核凭此重得全部 R/G/B/Z 与状态。
    std::string rec_err;
    if (!saveBenchRun(out_dir + "/bench_a_record.jsonl", ra, rec_err) ||
        !saveBenchRun(out_dir + "/bench_b_record.jsonl", rb, rec_err)) {
        std::cerr << rec_err << '\n';
        return 2;
    }
    // 机器可读的分账结论（CSV）。
    std::ostringstream csv;
    csv << "bench,channel,prior_start,prior_end,carry_start,carry_end,"
           "mutable_start,mutable_end,prior_preserved,narrowed\n";
    for (const auto& v : report.verdicts) {
        auto fmt = [](const std::vector<std::pair<long long, long long>>& rs) {
            std::ostringstream s;
            for (size_t i = 0; i < rs.size(); ++i)
                s << (i ? ";" : "") << rs[i].first << "-" << rs[i].second;
            return s.str();
        };
        csv << v.bench << ',' << v.channel << ','
            << (v.prior ? std::to_string(v.prior->start_uamps) : "") << ','
            << (v.prior ? std::to_string(v.prior->end_uamps) : "") << ','
            << fmt(v.carry_on) << ',' << fmt(v.mutable_part) << ','
            << (v.prior_preserved ? 1 : 0) << ',' << (v.narrowed ? 1 : 0) << '\n';
    }
    writeFile(out_dir + "/cross_bench_verdict.csv", csv.str());

    bool bad = !ra.endedNormally() || !rb.endedNormally();
    for (const auto& v : report.verdicts)
        if (!v.failure_notes.empty()) bad = true;
    return bad ? 3 : 0;
}

// 生成受控波形并跑全流程，用于资源/时限自检（20,000 点预算）。
int cmdStress(const std::vector<std::string>& args) {
    if (args.size() < 2 || args.size() > 4) { usage(); return 2; }
    const std::string& elf = args[0];
    long long n = std::stoll(args[1]);
    long long seed = 1234;
    for (size_t i = 2; i < args.size(); ++i)
        if (args[i] == "--seed" && i + 1 < args.size()) seed = std::stoll(args[++i]);

    char tmpl[] = "/tmp/shoremeter-stress-XXXXXX";
    if (!::mkdtemp(tmpl)) { std::cerr << "mkdtemp failed\n"; return 2; }
    std::string dir = tmpl;
    std::string wave = dir + "/wave.txt";
    std::string record = dir + "/record.jsonl";
    {
        std::ofstream f(wave);
        long long s = seed;
        for (long long i = 0; i < n; ++i) {
            // 确定性 LCG，覆盖 0..10000，含平台与换档。
            s = (s * 1103515245 + 12345) & 0x7fffffff;
            long long v = (s / 11) % 10001;
            if ((i % 17) == 0) v = 0;
            if ((i % 23) == 0) v = 2800;
            f << v << '\n';
        }
    }
    ModuleRun run = replayModule(elf, wave, "stress", 30);
    std::string err;
    saveRun(record, run, err);
    Declaration decl = composeDeclaration({assessRun(run)});
    RecheckReport rep = recheckAgainst(run, decl);
    long peak_rss_kb = 0;
    struct rusage ru {};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) peak_rss_kb = ru.ru_maxrss;
    std::cout << "stress n=" << n << " measured=" << run.measuredCount()
              << " protected=" << run.protectedCount()
              << " missing=" << run.missingCount() << " intervals="
              << decl.intervals.size() << " recheck applicable=" << rep.applicable
              << " needs_more=" << rep.needs_more << " rejected=" << rep.rejected
              << " peak_rss_kb=" << peak_rss_kb << " record=" << record << '\n';
    return run.endedNormally() ? 0 : 3;
}

int cmdBenchRerun(const std::vector<std::string>& args) {
    if (args.size() != 1) { usage(); return 2; }
    std::string err;
    BenchRun saved;
    if (!loadBenchRun(args[0], saved, err)) {
        std::cerr << err << '\n';
        return 2;
    }
    BenchRerunVerdict v = rerunBench(saved);
    std::cout << "bench=" << saved.bench << " hash_ok="
              << (v.hash_ok ? "true" : "false")
              << " identical=" << (v.identical ? "true" : "false") << '\n'
              << v.detail << '\n';
    if (!v.mismatch_seq.empty()) {
        std::cout << "mismatched seq:";
        for (long long s : v.mismatch_seq) std::cout << ' ' << s;
        std::cout << '\n';
    }
    return (v.identical && v.hash_ok) ? 0 : 5;
}

}  // namespace

int main(int argc, char** argv) {
    // 输出可能被 head 等提前关闭：忽略 SIGPIPE，由写入返回的 EPIPE 处理，
    // 避免子进程/管道场景下信号直接终止整个工具。
    ::signal(SIGPIPE, SIG_IGN);
    if (argc < 2) { usage(); return 2; }
    std::string cmd = argv[1];
    std::vector<std::string> args(argv + 2, argv + argc);
    try {
        if (cmd == "replay-module") return cmdReplayModule(args);
        if (cmd == "declare-module") return cmdDeclareModule(args);
        if (cmd == "recheck-module") return cmdRecheckModule(args);
        if (cmd == "rerun-module") return cmdRerunModule(args);
        if (cmd == "bench-replay") return cmdBenchReplay(args);
        if (cmd == "bench-rerun") return cmdBenchRerun(args);
        if (cmd == "stress") return cmdStress(args);
        usage();
        return 2;
    } catch (const std::exception& ex) {
        std::cerr << "fatal: " << ex.what() << '\n';
        return 2;
    }
}
