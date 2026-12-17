// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cstring>
#include <cstddef>
#include <functional>
#include <sched.h>
#include <vector>
namespace s2a {
struct CpuCapacity { unsigned id, capacity; };
// A missing reading or a homogeneous allowed set is not evidence of a faster core.
inline std::vector<unsigned> highest_capacity_cpus(const std::vector<CpuCapacity>& cpus) {
    if(cpus.empty()) return {};
    unsigned lo=cpus.front().capacity, hi=lo;
    for(const auto &cpu:cpus) { if(!cpu.capacity)return {}; lo=std::min(lo,cpu.capacity); hi=std::max(hi,cpu.capacity); }
    if(lo==hi)return {};
    std::vector<unsigned> out;
    for(const auto &cpu:cpus) if(cpu.capacity==hi)out.push_back(cpu.id);
    return out;
}
struct CapacityGroups { std::vector<unsigned> first, second, rest; };
inline CapacityGroups capacity_groups(const std::vector<CpuCapacity>& cpus) {
    unsigned first = 0, second = 0;
    for (const auto &cpu : cpus) {
        if (!cpu.capacity) return {};
        if (cpu.capacity > first) { second = first; first = cpu.capacity; }
        else if (cpu.capacity < first && cpu.capacity > second) second = cpu.capacity;
    }
    CapacityGroups groups;
    for (const auto &cpu : cpus) {
        if (cpu.capacity == first) groups.first.push_back(cpu.id);
        else {
            groups.rest.push_back(cpu.id);
            if (cpu.capacity == second) groups.second.push_back(cpu.id);
        }
    }
    for (auto *ids : {&groups.first, &groups.second, &groups.rest}) std::sort(ids->begin(), ids->end());
    return groups;
}
inline std::vector<unsigned> capacity_cpus(const std::vector<CpuCapacity>& cpus, const char *mode, int role) {
    if (!mode || cpus.empty() || role < 0 || role > 1) return {};
    if (!std::strcmp(mode,"split") || !std::strcmp(mode,"split2")) {
        auto groups = capacity_groups(cpus);
        if (role == 1) return groups.second.empty() ? groups.rest : groups.second;
        if (groups.second.empty()) return {};
        return {groups.first.back()};
    }
    auto sorted = cpus;
    for (const auto &cpu : sorted) if (!cpu.capacity) return {};
    std::sort(sorted.begin(), sorted.end(), [](const CpuCapacity &a, const CpuCapacity &b) {
        return a.capacity != b.capacity ? a.capacity > b.capacity : a.id > b.id;
    });
    if (std::strcmp(mode, "1") == 0) return highest_capacity_cpus(cpus);
    if (std::strcmp(mode, "top2grp") == 0) {
        unsigned first = sorted.front().capacity, second = 0;
        for (const auto &cpu : sorted) if (cpu.capacity < first) { second = cpu.capacity; break; }
        if (!second) return {};
        std::vector<unsigned> out;
        for (const auto &cpu : sorted) if (cpu.capacity >= second) out.push_back(cpu.id);
        return out;
    }
    return {};
}
// sd8g3-energy keeps audio and real-time threads off little cores (0,1) so they are not starved by background threads.
inline bool is_sd8g3_audio_or_rt_thread(const char *comm, int sched_policy) {
    if (sched_policy == SCHED_FIFO || sched_policy == SCHED_RR) return true;
    if (!comm || !*comm) return false;
    return std::strcmp(comm, "AudioRendererMa") == 0
        || std::strcmp(comm, "AudioProcessor.") == 0
        || std::strcmp(comm, "S2A.AAudio") == 0
        || std::strncmp(comm, "AAudio", 6) == 0
        || std::strncmp(comm, "AudioTrack", 10) == 0;
}
}
