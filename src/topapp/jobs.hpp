#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "topapp/details.hpp"
#include "topapp/leader.hpp"
#include "topapp/memory_counters.hpp"

// Jobs another program supervises, as groups of processes: which processes a
// job is, and what it holds by the same rules an app's row does.
//
// The sampler never sees that program. The Tray hands it the live jobs as
// plain data (JobRoot): a key, the root process, and whether the job is the
// root alone or the root and everything it started.
namespace gtg::topapp {

struct JobRoot {
    std::wstring key;
    // The process the job names; zero for none.
    std::uint32_t pid{};
    // The root's descendants are the job's too: a command line and what it
    // runs. A server or a window program is its root alone.
    bool tree{};
    // The job runs in WSL. Its pid is not a Windows process; the job is GTG's
    // WSL row when it is the only live WSL job.
    bool wsl{};

    [[nodiscard]] bool operator==(const JobRoot&) const = default;
};

using JobRoots = std::vector<JobRoot>;

// What one live job holds, for Details: like an app's row, a value per column
// the sweep measured, empty where it did not -- or everywhere, when the job's
// processes cannot be told (its root is gone, or two WSL jobs share WSL).
struct JobFigures {
    std::wstring key;
    std::uint32_t processes{};
    std::array<std::optional<double>, kColumnCount> values;

    [[nodiscard]] bool operator==(const JobFigures&) const = default;
};

// One process as attribution needs it.
struct ProcessNode {
    // Its creation time (FILETIME as one number): a pid alone can be reused.
    std::uint64_t created{};
    std::uint32_t parent{};
};

// How far up a chain of parents attribution looks.
inline constexpr int kMaxAncestry = 64;

// Which job each process belongs to, for one sweep.
//
// - A root counts only while it is the process first seen under that pid:
//   `pinned[i]` is roots[i]'s creation time, or nothing when it is gone or
//   could not be read.
// - A root that is not a tree is its root alone. A tree root also has every
//   descendant, found by walking up the parents; a parent created after its
//   child is a reused pid, and the walk stops there.
// - The nearest root that claims a process wins.
// - A WSL job has no Windows root: the processes of GTG's WSL row are the job
//   when exactly one live job runs in WSL, and nobody's when several do.
class JobMap {
public:
    JobMap(const JobRoots& roots, const std::vector<std::optional<std::uint64_t>>& pinned)
        : roots_(roots), pinned_(pinned) {
        std::size_t wsl_jobs = 0;
        for (std::size_t i = 0; i < roots.size(); ++i) {
            if (roots[i].wsl) {
                ++wsl_jobs;
                wsl_owner_ = i;
            } else if (roots[i].pid != 0 && i < pinned.size() && pinned[i]) {
                root_by_pid_.emplace(roots[i].pid, i);
            }
        }
        if (wsl_jobs != 1) wsl_owner_.reset();
    }

    // Whether job `index` has processes it can be told by.
    [[nodiscard]] bool Knowable(const std::size_t index) const noexcept {
        if (index >= roots_.size()) return false;
        if (roots_[index].wsl) return wsl_owner_ == index;
        return index < pinned_.size() && pinned_[index].has_value();
    }

    // The job `pid` belongs to, as an index into the roots. `wsl` says the
    // process is one of GTG's WSL row. `node_of(pid)` gives a process's node,
    // or nothing when it cannot be read.
    template <class NodeOf>
    [[nodiscard]] std::optional<std::size_t> Of(const std::uint32_t pid, const bool wsl,
                                                NodeOf&& node_of) {
        if (wsl) return wsl_owner_;
        if (const auto known = memo_.find(pid); known != memo_.end()) return known->second;
        std::optional<std::size_t> job;
        std::optional<ProcessNode> node = node_of(pid);
        std::uint32_t current = pid;
        for (int depth = 0; node && depth < kMaxAncestry; ++depth) {
            if (const auto root = root_by_pid_.find(current); root != root_by_pid_.end()) {
                const std::size_t index = root->second;
                if (*pinned_[index] == node->created && (current == pid || roots_[index].tree)) {
                    job = index;
                    break;
                }
            }
            const std::uint32_t parent = node->parent;
            if (parent == 0 || parent == current) break;
            std::optional<ProcessNode> above = node_of(parent);
            // A parent younger than its child is another process given the
            // dead parent's id.
            if (!above || above->created > node->created) break;
            current = parent;
            node = std::move(above);
        }
        memo_.emplace(pid, job);
        return job;
    }

private:
    const JobRoots& roots_;
    const std::vector<std::optional<std::uint64_t>>& pinned_;
    std::unordered_map<std::uint32_t, std::size_t> root_by_pid_;
    std::optional<std::size_t> wsl_owner_;
    std::unordered_map<std::uint32_t, std::optional<std::size_t>> memo_;
};

// What one process holds, as a sweep measured it: CPU and GPU in percent,
// VRAM in bytes, the network in bytes per second, and for RAM its private
// memory with the shareable part kept apart (AppMemory's rule).
struct ProcessFigures {
    std::wstring app;
    bool wsl{};
    std::array<std::optional<double>, kColumnCount> values;
    std::uint64_t shareable{};
};

// One sweep's figures, by job and by the apps outside every job.
struct JobTotals {
    // Indexed as the roots.
    std::vector<JobFigures> jobs;
    // Per column, each app's processes that are in no job.
    std::array<std::map<std::wstring, double>, kColumnCount> outside;
};

// Adds up `processes` by job and, outside the jobs, by app, with the app
// rules: every column summed, except RAM, which is the private memory summed
// plus the largest shareable part. A column not in `measured` stays empty for
// the jobs; a job that cannot be told stays empty everywhere.
template <class JobOfProcess>
[[nodiscard]] JobTotals Total(const JobRoots& roots,
                              const std::unordered_map<std::uint32_t, ProcessFigures>& processes,
                              const std::uint32_t measured, JobOfProcess&& job_of,
                              const JobMap& map) {
    JobTotals totals;
    totals.jobs.resize(roots.size());
    std::vector<AppMemory> job_memory(roots.size());
    std::map<std::wstring, AppMemory> outside_memory;
    constexpr auto kRam = static_cast<std::size_t>(Column::Ram);
    for (const auto& [pid, figures] : processes) {
        const std::optional<std::size_t> job = job_of(pid, figures);
        if (job) {
            JobFigures& sum = totals.jobs[*job];
            ++sum.processes;
            for (std::size_t c = 0; c < kColumnCount; ++c) {
                if (c == kRam || !figures.values[c]) continue;
                sum.values[c] = sum.values[c].value_or(0.0) + *figures.values[c];
            }
            if (figures.values[kRam]) {
                job_memory[*job].Add(static_cast<std::uint64_t>(*figures.values[kRam]),
                                     figures.shareable);
            }
            continue;
        }
        for (std::size_t c = 0; c < kColumnCount; ++c) {
            if (c == kRam || !figures.values[c]) continue;
            totals.outside[c][figures.app] += *figures.values[c];
        }
        if (figures.values[kRam]) {
            outside_memory[figures.app].Add(static_cast<std::uint64_t>(*figures.values[kRam]),
                                            figures.shareable);
        }
    }
    for (const auto& [app, memory] : outside_memory)
        totals.outside[kRam][app] = static_cast<double>(memory.Bytes());
    for (std::size_t j = 0; j < roots.size(); ++j) {
        JobFigures& sum = totals.jobs[j];
        sum.key = roots[j].key;
        if (!map.Knowable(j)) {
            sum.processes = 0;
            sum.values = {};
            continue;
        }
        if (sum.processes > 0) sum.values[kRam] = static_cast<double>(job_memory[j].Bytes());
        for (std::size_t c = 0; c < kColumnCount; ++c) {
            if ((measured & (1U << c)) == 0) {
                sum.values[c].reset();
            } else if (!sum.values[c]) {
                sum.values[c] = 0.0;
            }
        }
    }
    return totals;
}

// A job among the leader's candidates. The prefix is a control character, so
// no app's key -- a folded path, a service list, a system name -- can be
// mistaken for one.
inline constexpr wchar_t kJobCandidatePrefix = L'\x01';

[[nodiscard]] inline std::wstring JobCandidate(const std::wstring& key) {
    return std::wstring(1, kJobCandidatePrefix) + key;
}

// The job a leader's key names, or nothing when it names an app.
[[nodiscard]] inline std::optional<std::wstring> JobNamed(const std::wstring& candidate) {
    if (candidate.empty() || candidate.front() != kJobCandidatePrefix) return std::nullopt;
    return candidate.substr(1);
}

// One record's candidates for the job leader: every job that can be told, by
// what it holds of the record, and every app by what its processes outside
// the jobs hold. A job is then named only when it, and not some app outside
// it, is dominant -- by the rule that names apps (Leader).
[[nodiscard]] inline std::vector<Candidate> JobCandidates(const JobTotals& totals,
                                                          const Column column) {
    const auto c = static_cast<std::size_t>(column);
    std::vector<Candidate> candidates;
    for (const JobFigures& job : totals.jobs) {
        if (job.values[c]) candidates.push_back({JobCandidate(job.key), *job.values[c]});
    }
    for (const auto& [app, value] : totals.outside[c])
        candidates.push_back({app, value});
    return candidates;
}

}  // namespace gtg::topapp
