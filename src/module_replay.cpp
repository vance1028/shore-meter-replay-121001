#include "module_replay.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

#include "common.hpp"
#include "json.hpp"

namespace shoremeter {

const char* evidenceKindName(EvidenceKind k) {
    switch (k) {
        case EvidenceKind::Measured: return "measured";
        case EvidenceKind::ZeroProtected: return "zero_protected";
        case EvidenceKind::Missing: return "missing";
        case EvidenceKind::Malformed: return "malformed";
    }
    return "unknown";
}

static EvidenceKind kindFromName(const std::string& s) {
    if (s == "measured") return EvidenceKind::Measured;
    if (s == "zero_protected") return EvidenceKind::ZeroProtected;
    if (s == "malformed") return EvidenceKind::Malformed;
    return EvidenceKind::Missing;
}

bool loadWaveform(const std::string& path, std::vector<StimulusSample>& out,
                  std::string& error) {
    std::vector<std::string> lines;
    if (!readLines(path, lines)) {
        error = "cannot open waveform: " + path;
        return false;
    }
    out.clear();
    long long idx = 0;
    for (const std::string& raw : lines) {
        std::string line = trim(raw);
        if (line.empty()) {
            error = "blank line at sample " + std::to_string(idx + 1);
            return false;
        }
        long long value = 0;
        if (!parseInt(line, value)) {
            error = "non-integer sample at line " + std::to_string(idx + 1) + ": " + line;
            return false;
        }
        if (value < 0 || value > 10000) {
            error = "sample out of 0..10000 uA at line " + std::to_string(idx + 1) +
                    ": " + line;
            return false;
        }
        ++idx;
        out.push_back(StimulusSample{idx, value, (idx - 1) * 10});
    }
    if (out.empty()) {
        error = "waveform has no samples: " + path;
        return false;
    }
    return true;
}

ModuleRun replayModule(const std::string& elf_path, const std::string& wave_path,
                       const std::string& case_name, int timeout_seconds) {
    ModuleRun run;
    run.case_name = case_name;
    run.wave_path = wave_path;
    run.elf_path = elf_path;
    run.wave_sha256 = Sha256::ofFile(wave_path);
    run.elf_sha256 = Sha256::ofFile(elf_path);

    std::string wave_error;
    if (!loadWaveform(wave_path, run.stimulus, wave_error)) {
        run.exit_code = -1;
        run.stderr_tail.push_back(wave_error);
        return run;
    }

    std::string input_bytes;
    {
        std::ostringstream ss;
        for (const auto& s : run.stimulus) ss << s.truth_uamps << '\n';
        input_bytes = ss.str();
    }

    ProcessResult proc =
        runElfControlled(elf_path, input_bytes, 64u * 1024u * 1024u, timeout_seconds);
    run.exit_code = proc.exit_code;
    run.term_signal = proc.term_signal;
    run.timed_out = proc.timed_out;
    run.exec_ok = proc.exec_ok;
    run.output_corrupt = proc.output_corrupt;
    run.stderr_tail = proc.stderr_tail;

    run.evidence.reserve(run.stimulus.size());

    // 逐行解析，输出行数与激励按位置对齐；任何无法解析的行都单独留证，
    // 不跳过、不重排，保证后续样本仍能对上原始采样号。
    size_t out_pos = 0;
    for (size_t i = 0; i < run.stimulus.size(); ++i) {
        const StimulusSample& st = run.stimulus[i];
        ModuleEvidence ev;
        ev.index = st.index;
        ev.t_ms = st.t_ms;
        ev.truth_uamps = st.truth_uamps;
        ev.tolerance_uamps = toleranceUa(st.truth_uamps);

        if (out_pos >= proc.stdout_lines.size()) {
            ev.kind = EvidenceKind::Missing;
            if (run.first_missing_index == 0) run.first_missing_index = st.index;
        } else {
            const std::string& line = proc.stdout_lines[out_pos++];
            ev.raw_line = line;
            std::vector<std::string> fields = split(line, ',');
            if (fields.size() != 3) {
                ev.kind = EvidenceKind::Malformed;
            } else {
                long long rep_idx = 0, rep_val = 0;
                bool ok_idx = parseInt(trim(fields[0]), rep_idx);
                bool ok_val = parseInt(trim(fields[1]), rep_val);
                std::string status = trim(fields[2]);
                if (!ok_idx || !ok_val || rep_idx != st.index) {
                    ev.kind = EvidenceKind::Malformed;
                } else if (status == "M") {
                    ev.kind = EvidenceKind::Measured;
                    ev.reported_uamps = rep_val;
                    ev.within_tolerance =
                        std::llabs(rep_val - st.truth_uamps) <= ev.tolerance_uamps;
                } else if (status == "Z") {
                    ev.kind = EvidenceKind::ZeroProtected;
                    ev.reported_uamps = rep_val;  // 契约中为 0，但不作为数值
                } else {
                    ev.kind = EvidenceKind::Malformed;
                }
            }
        }
        run.evidence.push_back(ev);
    }

    // 输出行数多于激励：标记在尾部，视为模块异常输出。
    if (out_pos < proc.stdout_lines.size()) run.output_corrupt = true;
    // 任何 malformed 行同样使本次回放不可作为完整证据来源。
    for (const auto& e : run.evidence)
        if (e.kind == EvidenceKind::Malformed) run.output_corrupt = true;

    return run;
}

RerunVerdict rerunModule(const ModuleRun& saved, int timeout_seconds) {
    RerunVerdict verdict;
    ModuleRun again =
        replayModule(saved.elf_path, saved.wave_path, saved.case_name, timeout_seconds);

    verdict.hash_ok = again.wave_sha256 == saved.wave_sha256 &&
                      again.elf_sha256 == saved.elf_sha256;
    if (!verdict.hash_ok) {
        verdict.detail = "input or elf sha256 differs from saved record";
        verdict.identical = false;
        return verdict;
    }
    if (again.evidence.size() != saved.evidence.size()) {
        verdict.detail = "evidence count differs";
        verdict.identical = false;
        return verdict;
    }
    for (size_t i = 0; i < saved.evidence.size(); ++i) {
        const ModuleEvidence& a = saved.evidence[i];
        const ModuleEvidence& b = again.evidence[i];
        bool same = a.kind == b.kind && a.raw_line == b.raw_line &&
                    a.reported_uamps == b.reported_uamps &&
                    a.within_tolerance == b.within_tolerance;
        if (!same) verdict.mismatch_indexes.push_back(a.index);
    }
    verdict.identical = verdict.mismatch_indexes.empty() &&
                        again.exit_code == saved.exit_code &&
                        again.term_signal == saved.term_signal;
    if (!verdict.identical && verdict.detail.empty())
        verdict.detail = "saved raw lines not reproduced identically";
    else if (verdict.identical)
        verdict.detail = "all adopted reports and statuses reproduced";
    return verdict;
}

long long ModuleRun::confirmedCount() const {
    return std::count_if(evidence.begin(), evidence.end(),
                         [](const ModuleEvidence& e) {
                             return e.kind == EvidenceKind::Measured ||
                                    e.kind == EvidenceKind::ZeroProtected;
                         });
}
long long ModuleRun::measuredCount() const {
    return std::count_if(evidence.begin(), evidence.end(), [](const ModuleEvidence& e) {
        return e.kind == EvidenceKind::Measured;
    });
}
long long ModuleRun::protectedCount() const {
    return std::count_if(evidence.begin(), evidence.end(), [](const ModuleEvidence& e) {
        return e.kind == EvidenceKind::ZeroProtected;
    });
}
long long ModuleRun::missingCount() const {
    return std::count_if(evidence.begin(), evidence.end(), [](const ModuleEvidence& e) {
        return e.kind == EvidenceKind::Missing || e.kind == EvidenceKind::Malformed;
    });
}

static JsonValue evidenceToJson(const ModuleEvidence& e) {
    JsonValue o = JsonValue::makeObject();
    o.set("record", JsonValue::makeString("evidence"));
    o.set("index", JsonValue::makeNumber(static_cast<double>(e.index)));
    o.set("t_ms", JsonValue::makeNumber(static_cast<double>(e.t_ms)));
    o.set("truth_uamps", JsonValue::makeNumber(static_cast<double>(e.truth_uamps)));
    o.set("reported_uamps", JsonValue::makeNumber(static_cast<double>(e.reported_uamps)));
    o.set("kind", JsonValue::makeString(evidenceKindName(e.kind)));
    o.set("within_tolerance", JsonValue::makeBool(e.within_tolerance));
    o.set("tolerance_uamps", JsonValue::makeNumber(static_cast<double>(e.tolerance_uamps)));
    o.set("raw_line", JsonValue::makeString(e.raw_line));
    return o;
}

static bool evidenceFromJson(const JsonValue& o, ModuleEvidence& e) {
    auto* r = o.get("record");
    if (!r || r->asString() != "evidence") return false;
    e.index = o.get("index")->asInt();
    e.t_ms = o.get("t_ms")->asInt();
    e.truth_uamps = o.get("truth_uamps")->asInt();
    e.reported_uamps = o.get("reported_uamps")->asInt();
    e.kind = kindFromName(o.get("kind")->asString());
    e.within_tolerance = o.get("within_tolerance")->asBool();
    e.tolerance_uamps = o.get("tolerance_uamps")->asInt();
    e.raw_line = o.get("raw_line")->asString();
    return true;
}

std::string serializeRun(const ModuleRun& run) {
    std::ostringstream ss;
    JsonValue header = JsonValue::makeObject();
    header.set("record", JsonValue::makeString("module_run_header"));
    header.set("schema", JsonValue::makeString("shoremeter-module-v1"));
    header.set("case_name", JsonValue::makeString(run.case_name));
    header.set("wave_path", JsonValue::makeString(run.wave_path));
    header.set("elf_path", JsonValue::makeString(run.elf_path));
    header.set("wave_sha256", JsonValue::makeString(run.wave_sha256));
    header.set("elf_sha256", JsonValue::makeString(run.elf_sha256));
    header.set("sample_interval_ms", JsonValue::makeNumber(10));
    header.set("sample_count",
               JsonValue::makeNumber(static_cast<double>(run.stimulus.size())));
    header.set("exit_code", JsonValue::makeNumber(run.exit_code));
    header.set("term_signal", JsonValue::makeNumber(run.term_signal));
    header.set("timed_out", JsonValue::makeBool(run.timed_out));
    header.set("exec_ok", JsonValue::makeBool(run.exec_ok));
    header.set("output_corrupt", JsonValue::makeBool(run.output_corrupt));
    header.set("first_missing_index",
               JsonValue::makeNumber(static_cast<double>(run.first_missing_index)));
    JsonValue err = JsonValue::makeArray();
    for (const auto& l : run.stderr_tail) err.array.push_back(JsonValue::makeString(l));
    header.set("stderr_tail", err);
    ss << jsonDump(header) << '\n';
    for (const auto& e : run.evidence) ss << jsonDump(evidenceToJson(e)) << '\n';
    return ss.str();
}

bool deserializeRun(const std::string& jsonl, ModuleRun& run, std::string& error) {
    run = ModuleRun();
    std::istringstream ss(jsonl);
    std::string line;
    bool have_header = false;
    while (std::getline(ss, line)) {
        if (line.empty()) continue;
        JsonValue v;
        if (!jsonParse(line, v, error)) return false;
        auto* rec = v.get("record");
        if (!rec) {
            error = "record marker missing";
            return false;
        }
        if (rec->asString() == "module_run_header") {
            have_header = true;
            run.case_name = v.get("case_name")->asString();
            run.wave_path = v.get("wave_path")->asString();
            run.elf_path = v.get("elf_path")->asString();
            run.wave_sha256 = v.get("wave_sha256")->asString();
            run.elf_sha256 = v.get("elf_sha256")->asString();
            run.exit_code = v.get("exit_code")->asInt(-1);
            run.term_signal = v.get("term_signal")->asInt();
            run.timed_out = v.get("timed_out")->asBool();
            run.exec_ok = v.get("exec_ok")->asBool();
            run.output_corrupt = v.get("output_corrupt")->asBool();
            run.first_missing_index = v.get("first_missing_index")->asInt();
            if (auto* er = v.get("stderr_tail"); er && er->type == JsonValue::Type::Array) {
                for (const auto& x : er->array)
                    run.stderr_tail.push_back(x.asString());
            }
        } else if (rec->asString() == "evidence") {
            ModuleEvidence e;
            if (!evidenceFromJson(v, e)) {
                error = "bad evidence record";
                return false;
            }
            run.evidence.push_back(e);
            run.stimulus.push_back(
                StimulusSample{e.index, e.truth_uamps, e.t_ms});
        } else {
            error = "unknown record type: " + rec->asString();
            return false;
        }
    }
    if (!have_header) {
        error = "missing header record";
        return false;
    }
    return true;
}

bool saveRun(const std::string& path, const ModuleRun& run, std::string& error) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        error = "cannot write record: " + path;
        return false;
    }
    f << serializeRun(run);
    return static_cast<bool>(f);
}

bool loadRun(const std::string& path, ModuleRun& run, std::string& error) {
    std::string bytes;
    if (!readAll(path, bytes)) {
        error = "cannot read record: " + path;
        return false;
    }
    return deserializeRun(bytes, run, error);
}

}  // namespace shoremeter
