// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <functional>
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

// 上屏停了多久算加载卡顿。闲时降帧（idle_pace.c）主动把上屏拉长到 33 毫秒一次，抖一下就过 50 毫秒，会误唤醒大核，
// 所以闲时门槛放到 100 毫秒。不能闲时一律不判：闲时标志只在下一次上屏或有输入时才清，画面静止时游戏自己转进加载，
// 上屏停住、标志一直是 1，整段加载就都用不上大核。
inline constexpr uint64_t PRESENT_STALL_NS = 50000000ULL, PRESENT_STALL_IDLE_NS = 100000000ULL;
inline bool present_stalled(uint64_t present_cnt, uint64_t last_present_ns,
                            uint64_t now_ns, bool idle_active) {
    const uint64_t threshold_ns = idle_active ? PRESENT_STALL_IDLE_NS : PRESENT_STALL_NS;
    return present_cnt > 0ULL && last_present_ns > 0ULL &&
           now_ns > last_present_ns && (now_ns - last_present_ns) > threshold_ns;
}
}
