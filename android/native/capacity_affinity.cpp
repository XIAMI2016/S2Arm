// SPDX-License-Identifier: Apache-2.0
// Reversible host placement; never changes guest virtual-core policy.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cstdlib>
#include "capacity_affinity.h"
#include "capacity_policy.h"
#include "capacity_snapshot.h"
#if defined(S2A_CAPACITY_TEST)
static bool s2a_debug_entries_open() { const char *v=std::getenv("S2A_TEST_DEBUG_GATE"); return v && v[0]=='1'; }
#else
#include "debug_gate.h"
#include "idle_pace.h"
#endif
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <condition_variable>
#include <cstdarg>
#include <chrono>
#include <climits>
#ifdef __ANDROID__
#include <android/log.h>
#endif
#include <map>
#include <set>
#include <dirent.h>
#include <unordered_map>
#include <pthread.h>
#include <string>
#include <vector>

namespace {
std::mutex mu;
struct Slot { pid_t tid=0, creator=0; bool recorder=false; cpu_set_t *original=nullptr, *preferred=nullptr, *scratch=nullptr; size_t bytes=0; bool applied=false;
    bool external=false;
    unsigned reapplied=0;
    std::string last_drift;
} slots[2];
// Only threads observed through our linker wrapper are known; other coverage is unknown.
std::map<pid_t,std::string> wrapped_original;
bool foreground=true;
bool stopping=false;
bool topology_failed=false;
void placement_log(const char *fmt, ...) {
    va_list args; va_start(args,fmt);
#ifdef __ANDROID__
    __android_log_vprint(ANDROID_LOG_INFO,"S2Arm",fmt,args);
#else
    std::vfprintf(stderr,fmt,args); std::fputc('\n',stderr);
#endif
    va_end(args);
}
std::string ids_string(const std::vector<unsigned> &ids) {
    std::string s;
    for (unsigned id:ids) { if (!s.empty()) s+=","; s+=std::to_string(id); }
    return s.empty()?"-":s;
}
// Only registered role threads can inherit a narrowed mask. Avoid touching
// global placement state on unrelated or pre-initialization pthread calls.
thread_local bool role_thread=false;
long long boot_us() { timespec t{}; return clock_gettime(CLOCK_BOOTTIME, &t)==0 ? static_cast<long long>(t.tv_sec)*1000000LL+t.tv_nsec/1000 : -1; }
std::string mask_string(const cpu_set_t *mask, size_t bytes) {
    std::string out;
    for(size_t i=0;i<bytes*8;++i) if(CPU_ISSET_S(i,bytes,mask)) {
        if(!out.empty()) out+=",";
        out+=std::to_string(i);
    }
    return out.empty()?"-":out;
}
// Production defaults to split. Debug mode may explicitly disable or select another strategy.
const char *read_capacity_mode() {
    if (s2a_debug_entries_open()) {
        const char *v = std::getenv("S2A_DEBUG_CAPACITY_AFFINITY");
        if (v) {
            if (!std::strcmp(v,"0")) return "0";
            if (!std::strcmp(v,"1")) return "1";
            if (!std::strcmp(v,"split")) return "split";
            if (!std::strcmp(v,"split2")) return "split2";
            if (!std::strcmp(v,"top2grp")) return "top2grp";
        }
    }
    return "split";
}
// pthread_create can be called before debug_env is installed. Observe without
// freezing until the first guest role registers after debug environment seal.
std::atomic<const char *> frozen_mode{nullptr};
const char *capacity_mode() {
    const char *mode = frozen_mode.load(std::memory_order_acquire);
    return mode ? mode : read_capacity_mode();
}
void freeze_mode() {
    if (!frozen_mode.load(std::memory_order_relaxed)) {
        frozen_mode.store(read_capacity_mode(),std::memory_order_release);
    }
}
#if defined(S2A_CAPACITY_TEST)
extern "C" void s2a_capacity_test_reset_mode() { frozen_mode.store(nullptr, std::memory_order_release); topology_failed=false; }
#endif
bool enabled() { return std::strcmp(capacity_mode(), "0") != 0; }
void debug_log(const char *fmt, ...) {
    if (!s2a_debug_entries_open()) return;
    va_list args; va_start(args, fmt); std::vfprintf(stderr, fmt, args); va_end(args);
}
void clear(Slot &s) { if(s.original) CPU_FREE(s.original); if(s.preferred) CPU_FREE(s.preferred); if(s.scratch) CPU_FREE(s.scratch); s.original=s.preferred=s.scratch=nullptr; s.bytes=0; s.applied=false; }
void restore(Slot &s, int role, bool report) {
    if(!s.applied) { clear(s); return; }
    cpu_set_t *actual=s.scratch;
    int rc=sched_getaffinity(s.tid,s.bytes,actual), er=rc?errno:0;
    if(!rc && CPU_EQUAL_S(s.bytes,actual,s.preferred)) {
        s.external=false;
        rc=sched_setaffinity(s.tid,s.bytes,s.original); er=rc?errno:0;
        if(!rc) { rc=sched_getaffinity(s.tid,s.bytes,actual); er=rc?errno:0; if(!rc && !CPU_EQUAL_S(s.bytes,actual,s.original)) er=EAGAIN; }
    } else if(!rc) {
        s.external = !CPU_EQUAL_S(s.bytes,actual,s.original);
        er=EAGAIN;
    }
    if (er) std::fprintf(stderr,"[s2a-capacity] role=%d tid=%d restore=unverified errno=%d\n",role,s.tid,er);
    else if(report) debug_log("[s2a-capacity] role=%d tid=%d boot_us=%lld restore=verified errno=0\n",role,s.tid,boot_us());
    s.last_drift.clear();
    clear(s);
}
// Fail closed to mode0 for both roles: a partial placement is not split.
void fallback_to_mode0(int role, pid_t tid, const char *reason, int error) {
    std::fprintf(stderr,"[s2a-capacity] fallback=mode0 role=%d tid=%d reason=%s errno=%d\n",role,tid,reason,error);
    topology_failed=true;
    for (int i=0; i<2; ++i) restore(slots[i],i,true);
}
// 6+2 同构两档（骁龙 8 Elite Gen 5：cpu0-5 与 cpu6-7 是同一种核、只差主频 3.63 / 4.61 GHz，算力比约 0.79）。
// 只按核数认会把「2 大核 + 6 个小核」的中端芯片也认进来（小核算力不到大核一半），把角色和游戏线程挪到小核上；
// 所以还要低档算力不低于高档的六成。取放核与调度节拍两处共用这一个判据。
bool oryon_6p2(const std::set<unsigned> &tiers, size_t top_n, size_t second_n) {
    if (tiers.size() != 2 || top_n < 2 || second_n < 6) return false;
    return *tiers.begin() * 10u >= *tiers.rbegin() * 6u;
}

void apply(Slot &s,int role) {
  try {
    if (!s.tid || s.applied || s.external) return;
    const char *mode=capacity_mode();
    const bool act=enabled();
    auto failed=[&](const char *reason,int error) {
        placement_log("[s2a-capacity] role=%d tid=%d mode=%s role0_mask=? role1_mask=? actual=? result=%s errno=%d",
                      role,s.tid,mode,reason,error);
        if (act && foreground && !stopping && !topology_failed) fallback_to_mode0(role,s.tid,reason,error); else clear(s);
    };
    long cpus=sysconf(_SC_NPROCESSORS_CONF);
    if(cpus<=0 || cpus>65536) { failed("cpu-count",EINVAL); return; }
    size_t n=static_cast<size_t>(cpus); s.bytes=CPU_ALLOC_SIZE(n); s.original=CPU_ALLOC(n); s.preferred=CPU_ALLOC(n); s.scratch=CPU_ALLOC(n);
    if(!s.original || !s.preferred || !s.scratch) { failed("allocation",ENOMEM); return; }
    CPU_ZERO_S(s.bytes,s.original); CPU_ZERO_S(s.bytes,s.preferred);
    if(sched_getaffinity(s.tid,s.bytes,s.original)) { int er=errno; failed("get-affinity",er); return; }
    // A direct recorder can inherit the creator's narrowed mask at pthread_create. Only use the
    // registered creator's original mask after matching its actual inherited placement.
    const Slot &creator=slots[0];
    const bool inherits=s.recorder && creator.applied && creator.tid==s.creator &&
                  creator.bytes==s.bytes && CPU_EQUAL_S(s.bytes,s.original,creator.preferred);
    const cpu_set_t *allowed=inherits ? creator.original : s.original;
    std::vector<s2a::CpuCapacity> cap;
    for(size_t i=0;i<n;++i) {
        char path[512];
#if defined(S2A_CAPACITY_TEST)
        const char *root=std::getenv("S2A_TEST_CPU_ROOT");
        std::snprintf(path,sizeof(path),"%s/cpu%zu/cpu_capacity",root?root:"",i);
#else
        std::snprintf(path,sizeof(path),"/sys/devices/system/cpu/cpu%zu/cpu_capacity",i);
#endif
        FILE *f=std::fopen(path,"r");
        if (!f) { failed("capacity-unavailable",errno); return; }
        int v=0; bool ok=std::fscanf(f,"%d",&v)==1 && v>0; std::fclose(f);
        if (!ok) { failed("capacity-unavailable",EINVAL); return; }
        cap.push_back({static_cast<unsigned>(i),static_cast<unsigned>(v)});
    }
    const auto groups=s2a::capacity_groups(cap);
    // Detect 4-tier heterogeneous ARM64 SoC (e.g. SD8G3: little + 3x midA + 2x midB + prime).
    // Consolidating onto second_tier keeps prime (X4) and secondary midB rail completely idle.
    std::set<unsigned> tiers_set;
    for (const auto &c_ : cap) if (c_.capacity > 0) tiers_set.insert(c_.capacity);
    const bool consolidate_4tier = tiers_set.size() >= 4 && groups.second.size() >= 3;
    const bool consolidate_2tier_oryon = !consolidate_4tier && oryon_6p2(tiers_set, groups.first.size(), groups.second.size());
    std::vector<unsigned> oryon_fg;
    if (consolidate_2tier_oryon) {
        for (size_t idx = 2; idx < groups.second.size(); ++idx) oryon_fg.push_back(groups.second[idx]);
    }
    auto intersect_allowed = [&](std::vector<unsigned> ids) {
        ids.erase(std::remove_if(ids.begin(), ids.end(), [&](unsigned cpu) {
            return !CPU_ISSET_S(cpu,s.bytes,allowed);
        }),ids.end());
        return ids;
    };
    auto main=intersect_allowed(consolidate_4tier ? groups.second : (consolidate_2tier_oryon ? oryon_fg : s2a::capacity_cpus(cap,mode,0)));
    if (main.empty() && (!std::strcmp(mode,"split") || !std::strcmp(mode,"split2")) && !groups.second.empty()) {
        const auto top=intersect_allowed(groups.first);
        if (!top.empty()) main={top.back()};
    }
    const auto record=intersect_allowed(consolidate_4tier ? groups.second : (consolidate_2tier_oryon ? oryon_fg : s2a::capacity_cpus(cap,mode,1)));
    const auto &selected=role==0 ? main : record;
    const auto original=mask_string(s.original,s.bytes);
    const auto allowed_ids=mask_string(allowed,s.bytes);
    const std::string main_plan=main.empty()?allowed_ids:ids_string(main);
    const std::string record_plan=record.empty() ? allowed_ids : ids_string(record);
    auto report=[&](const char *result,int error,const std::string &actual) {
        placement_log("[s2a-capacity] role=%d tid=%d mode=%s allowed=%s highest=%s second=%s role0_mask=%s role1_mask=%s actual=%s result=%s errno=%d",
            role,s.tid,mode,allowed_ids.c_str(),ids_string(groups.first).c_str(),ids_string(groups.second).c_str(),
            main_plan.c_str(),record_plan.c_str(),actual.c_str(),result,error);
    };
    if (!act || !foreground || stopping || topology_failed) {
        report(!act?"observe":topology_failed?"latched":"inactive",0,original); clear(s); return;
    }
    if (selected.empty()) {
        const char *reason = groups.second.empty() ? "homogeneous" : "no-allowed-target";
        report(reason,0,original);
        clear(s);
        return;
    }
    for(unsigned i:selected) CPU_SET_S(i,s.bytes,s.preferred);
    if(sched_setaffinity(s.tid,s.bytes,s.preferred)) {
        int er=errno; report("set-affinity",er,original); fallback_to_mode0(role,s.tid,"set-affinity",er); return;
    }
    if (inherits) std::memcpy(s.original,allowed,s.bytes);
    s.applied=true;
    cpu_set_t *actual=s.scratch;
    int er=0;
    if(actual && sched_getaffinity(s.tid,s.bytes,actual)) er=errno;
    if(actual && !er && !CPU_EQUAL_S(s.bytes,actual,s.preferred)) er=EAGAIN;
    if (er) { report("apply-readback",er,"?"); fallback_to_mode0(role,s.tid,"apply-readback",er); return; }
    const auto verified=mask_string(actual,s.bytes);
    report("applied",0,verified);
    if (s2a_debug_entries_open()) {
        const auto extremes=std::minmax_element(cap.begin(),cap.end(),[](const auto &a,const auto &b){ return a.capacity<b.capacity; });
        debug_log("[s2a-capacity] role=%d tid=%d boot_us=%lld mode=%s allowed=%s requested=%s actual=%s capacity=%u..%u apply=verified errno=0\n",
            role,s.tid,boot_us(),mode,allowed_ids.c_str(),verified.c_str(),verified.c_str(),
            extremes.first->capacity,extremes.second->capacity);
    }
  } catch (...) {
    // Diagnostic allocation must not terminate the game; undo any placement we made.
    fallback_to_mode0(role,s.tid,"allocation",ENOMEM);
  }
}
std::condition_variable sample_cv;
pthread_t sampler{};
bool sampling=false;
uintptr_t sampler_generation=0;
static std::atomic<uint64_t> g_cap_present_cnt{0};
static std::atomic<uint64_t> g_cap_last_present_ns{0};
// 只有 4 档 / 6+2 两档计划的调度节拍会写这两个量；其他设备上必须保持 false，否则放置核对永远跳过、采样一直 350 ms 快轮询
static std::atomic<bool> g_cap_wide_active{false};
static std::atomic<bool> g_cap_fast_poll{false};

static uint64_t cap_mono_ns() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

extern "C" void s2a_capacity_note_present(uint64_t now_ns) {
    g_cap_present_cnt.fetch_add(1, std::memory_order_relaxed);
    g_cap_last_present_ns.store(now_ns ? now_ns : cap_mono_ns(), std::memory_order_relaxed);
}

void check_placement(int role) {
    Slot &s=slots[role];
    if (g_cap_wide_active.load(std::memory_order_relaxed)) return;
    if (!s.applied || !foreground || stopping) return;
    if (sched_getaffinity(s.tid,s.bytes,s.scratch)) {
        const int error=errno;
        placement_log("[s2a-capacity] role=%d tid=%d result=check-failed errno=%d",role,s.tid,error);
        fallback_to_mode0(role,s.tid,"get-affinity",error);
        return;
    }
    if (CPU_EQUAL_S(s.bytes,s.scratch,s.preferred)) {
        s.last_drift.clear();
        s.external=false;
        return;
    }
    const std::string actual=mask_string(s.scratch,s.bytes);
    const auto original=mask_string(s.original,s.bytes);
    const bool reset=CPU_EQUAL_S(s.bytes,s.scratch,s.original);
    s.external=!reset;
    // apply() constructed preferred by intersecting with original, including for
    // an inherited recorder. Equality with original therefore implies containment.
    const char *result="external-drift";
    int error=0;
    if (reset) {
        if (sched_setaffinity(s.tid,s.bytes,s.preferred) || sched_getaffinity(s.tid,s.bytes,s.scratch))
            error=errno;
        else if (!CPU_EQUAL_S(s.bytes,s.scratch,s.preferred)) error=EAGAIN;
        result=error ? "reapply-failed" : "reapplied";
        if (!error) ++s.reapplied;
    }
    if (s.last_drift!=actual || (reset && !error))
        placement_log("[s2a-capacity] role=%d tid=%d boot_us=%lld actual=%s original=%s preferred=%s result=%s count=%u errno=%d",
                      role,s.tid,boot_us(),actual.c_str(),original.c_str(),mask_string(s.preferred,s.bytes).c_str(),
                      result,s.reapplied,error);
    if (reset && !error) s.last_drift.clear();
    else s.last_drift=actual;
}
#if !defined(S2A_CAPACITY_TEST)
extern "C" void s2a_sd8g3_rebalance_tick(void);
#endif
void *sample_roles(void *arg) {
    s2a_capacity_pin_little();
#if !defined(S2A_CAPACITY_TEST)
    s2a_sd8g3_rebalance_tick();
#endif
    const uintptr_t generation=reinterpret_cast<uintptr_t>(arg);
    std::unique_lock<std::mutex> lock(mu);
    while (sampling && generation==sampler_generation) {
        if (!foreground) {
            sample_cv.wait(lock);
            continue;
        }
        const auto sleep_ms = g_cap_fast_poll.load(std::memory_order_relaxed) ? std::chrono::milliseconds(350) : std::chrono::milliseconds(1000);
        if (sample_cv.wait_for(lock,sleep_ms) != std::cv_status::timeout)
            continue;
        if (foreground && sampling && generation==sampler_generation) {
            try {
                for (int role=0;role<2;++role) check_placement(role);
            } catch (...) { placement_log("[s2a-capacity] placement check failed: allocation"); }
#if !defined(S2A_CAPACITY_TEST)
            lock.unlock();
            s2a_sd8g3_rebalance_tick();
            lock.lock();
#endif
        }
    }
    return nullptr;
}
#if defined(S2A_CAPACITY_WRAP)
extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
#endif
void start_sampling() {
    if (sampling) return;
    void *arg=reinterpret_cast<void *>(++sampler_generation);
#if defined(S2A_CAPACITY_WRAP)
    const int err=__real_pthread_create(&sampler,nullptr,sample_roles,arg);
#else
    const int err=pthread_create(&sampler,nullptr,sample_roles,arg);
#endif
    sampling=err==0;
    if (err) placement_log("[s2a-capacity] placement worker start=failed errno=%d",err);
}
// Join outside the state mutex, allowing the worker to observe its generation's stop.
void stop_sampling(std::unique_lock<std::mutex> &lock) {
    if (!sampling) return;
    const pthread_t old=sampler;
    sampling=false;
    sample_cv.notify_all();
    lock.unlock();
    pthread_join(old,nullptr);
}

}
static void enter_role(int role, bool recorder, pid_t creator) {
    if (role<0 || role>1) return;
    std::lock_guard<std::mutex> lock(mu);
    Slot &s=slots[role];
    if (s.tid || stopping) return;
    freeze_mode();
    s.tid=static_cast<pid_t>(syscall(SYS_gettid)); s.recorder=recorder; s.creator=creator;
    role_thread=true;
    apply(s,role);
    if (enabled()) start_sampling();
}
extern "C" void s2a_capacity_enter(int role) { enter_role(role,false,0); }
extern "C" void s2a_capacity_enter_recorder(int creator) { enter_role(1,true,creator); }
// 新建的游戏线程进游戏代码之前调：Linux 上新线程继承创建者的亲和掩码，角色线程（游戏主线程）被收窄到一个核之后，
// 它建出来的游戏线程会全部挤在那一个核上——游戏的作业系统是「几条线程并行干活、主线程自旋等它们干完」，同核轮转时
// 自旋的那条把时间片吃掉、干活的排不上（真机取样：一局标题画面 73% 的 CPU 在那个自旋循环里，三条游戏线程的掩码都是同一个核）。
// 这里把「掩码正好等于某个角色收窄后掩码」的非角色线程放回那个角色原来的宽掩码；别的线程不动。
namespace {
struct ClusterPlan {
    bool ready = false;
    bool active_4tier = false;
    bool active_2tier_oryon = false;
    std::vector<unsigned> guest_cpus;
    std::vector<unsigned> little_cpus;
    std::vector<unsigned> mid_a_cpus;
    std::vector<unsigned> mid_all_cpus;
};
const ClusterPlan &cluster_plan() {
    static ClusterPlan plan;
    static std::once_flag once;
    std::call_once(once, [&]() {
        long cpus = sysconf(_SC_NPROCESSORS_CONF);
        if (cpus <= 0 || cpus > 1024) return;
        std::vector<s2a::CpuCapacity> cap;
        std::set<unsigned> tiers;
        for (long i = 0; i < cpus; ++i) {
            char path[128];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/cpu_capacity", i);
            FILE *f = std::fopen(path, "r");
            if (!f) return;
            int v = 0; bool ok = std::fscanf(f, "%d", &v) == 1 && v > 0; std::fclose(f);
            if (!ok) return;
            cap.push_back({static_cast<unsigned>(i), static_cast<unsigned>(v)});
            tiers.insert(static_cast<unsigned>(v));
        }
        if (tiers.size() < 2) return;
        unsigned lo_cap = *tiers.begin();
        for (const auto &c_ : cap) if (c_.capacity == lo_cap) plan.little_cpus.push_back(c_.id);
        const auto groups = s2a::capacity_groups(cap);
        if (tiers.size() >= 4 && groups.second.size() >= 3 && plan.little_cpus.size() >= 2) {
            plan.active_4tier = true;
            plan.guest_cpus = groups.rest;
            plan.mid_a_cpus = groups.second;
            for (unsigned id : groups.rest) {
                if (std::find(plan.little_cpus.begin(), plan.little_cpus.end(), id) == plan.little_cpus.end())
                    plan.mid_all_cpus.push_back(id);
            }
            placement_log("[s2a-capacity] 4-tier SD8G3 v4 policy: midA=%s midAll=%s little=%s (boot/load burst enabled)",
                          ids_string(plan.mid_a_cpus).c_str(), ids_string(plan.mid_all_cpus).c_str(),
                          ids_string(plan.little_cpus).c_str());
        } else if (oryon_6p2(tiers, groups.first.size(), groups.second.size())) {
            // 2-tier Oryon 6+2 SoC (Snapdragon 8 Elite Gen 5: cpu0-5 @ 3.63GHz + cpu6-7 @ 4.61GHz Prime).
            // Steady state: light -> cpu0-1, heavy -> cpu2-5 (Prime cpu6-7 parked with 0 leaks).
            // Boot / Loading / Present-Stall / Single-Thread Saturation: unpark Prime cpu6-7 onto heavy (cpu2-7)!
            plan.active_2tier_oryon = true;
            plan.little_cpus.assign(groups.second.begin(), groups.second.begin() + 2);
            plan.mid_a_cpus.assign(groups.second.begin() + 2, groups.second.end());
            plan.guest_cpus = groups.second;
            plan.mid_all_cpus = plan.mid_a_cpus;
            for (unsigned id : groups.first) plan.mid_all_cpus.push_back(id);
            placement_log("[s2a-capacity] 2-tier Oryon v4 policy: fg=%s little=%s burst=%s (boot/load prime unpark enabled)",
                          ids_string(plan.mid_a_cpus).c_str(), ids_string(plan.little_cpus).c_str(),
                          ids_string(plan.mid_all_cpus).c_str());
        }
        plan.ready = true;
    });
    return plan;
}
void apply_cpu_list_tid(pid_t tid, const std::vector<unsigned> &target, bool intersect_cur) {
    if (target.empty()) return;
    long cpus = sysconf(_SC_NPROCESSORS_CONF);
    if (cpus <= 0 || cpus > 1024) return;
    size_t bytes = CPU_ALLOC_SIZE(static_cast<size_t>(cpus));
    cpu_set_t *cur = CPU_ALLOC(static_cast<size_t>(cpus));
    cpu_set_t *want = CPU_ALLOC(static_cast<size_t>(cpus));
    if (!cur || !want) { if (cur) CPU_FREE(cur); if (want) CPU_FREE(want); return; }
    CPU_ZERO_S(bytes, cur); CPU_ZERO_S(bytes, want);
    bool have_cur = (sched_getaffinity(tid, bytes, cur) == 0);
    int cnt = 0;
    for (unsigned id : target) {
        if (static_cast<long>(id) < cpus && (!intersect_cur || !have_cur || CPU_ISSET_S(id, bytes, cur))) {
            CPU_SET_S(id, bytes, want); cnt++;
        }
    }
    if (cnt > 0 && (!have_cur || !CPU_EQUAL_S(bytes, cur, want)))
        (void)sched_setaffinity(tid, bytes, want);
    CPU_FREE(cur); CPU_FREE(want);
}
void apply_cpu_list_self(const std::vector<unsigned> &target) {
    apply_cpu_list_tid(0, target, true);
}
struct TidTrack {
    uint64_t last_ticks = 0;
    int tier = -1;       // 0 = little, 1 = fg (midA), 2 = burst (midAll / +Prime)
    int cool_ticks = 0;
    uint32_t gen = 0;
};
} // namespace
#if !defined(S2A_CAPACITY_TEST)
extern "C" void s2a_sd8g3_rebalance_tick(void) {
    const auto &p = cluster_plan();
    if (!p.ready || (!p.active_4tier && !p.active_2tier_oryon) || p.mid_a_cpus.empty() || p.little_cpus.empty()) return;
    static std::unordered_map<pid_t, TidTrack> tracked;
    static uint32_t tick_gen = 0;
    static uint32_t call_cnt = 0;
    static uint64_t last_tick_ns = 0;
    static int last_heavy = -1, last_light = -1, last_wide = -1;
    static bool wide_active = true;   // Start in boot turbo so cold boot uses full 4.61 GHz Prime!
    static int wide_cool = 0;

    const uint64_t now_ns = cap_mono_ns();
    const uint64_t p_cnt = g_cap_present_cnt.load(std::memory_order_relaxed);
    const uint64_t p_last = g_cap_last_present_ns.load(std::memory_order_relaxed);
    const bool idle_now = (s2a_idle_is_active() != 0);
    const bool in_boot = (p_cnt < 120ULL);
    const bool present_stalled = s2a::present_stalled(p_cnt, p_last, now_ns, idle_now);

    call_cnt++;
    if (!in_boot && !present_stalled && !wide_active && call_cnt > 12 && (call_cnt & 1U) != 0U) return;

    const uint64_t elapsed_ms = (last_tick_ns > 0 && now_ns > last_tick_ns)
        ? std::max<uint64_t>(100ULL, (now_ns - last_tick_ns) / 1000000ULL)
        : 1000ULL;
    last_tick_ns = now_ns;

    tick_gen++;
    const long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) return;
    const pid_t self_tid = static_cast<pid_t>(syscall(SYS_gettid));
    const pid_t main_pid = getpid();
    DIR *dir = opendir("/proc/self/task");
    if (!dir) return;
    std::vector<pid_t> heavy_tids, light_tids;
    uint64_t total_heavy_pct = 0;
    uint64_t max_single_pct = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        pid_t tid = static_cast<pid_t>(std::atoi(de->d_name));
        if (tid <= 0 || tid == self_tid) continue;
        char path[96], buf[512];
        std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
        FILE *f = std::fopen(path, "r");
        if (!f) continue;
        size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        if (n == 0) continue;
        buf[n] = '\0';
        char *lp = std::strchr(buf, '(');
        char *rp = std::strrchr(buf, ')');
        if (!lp || !rp || rp <= lp) continue;
        std::string comm(lp + 1, static_cast<size_t>(rp - lp - 1));
        const char *q = rp + 2;
        unsigned long long ut = 0, st = 0;
        int fld = 3;
        while (*q && fld <= 15) {
            while (*q == ' ') q++;
            if (fld == 14) ut = std::strtoull(q, nullptr, 10);
            else if (fld == 15) { st = std::strtoull(q, nullptr, 10); break; }
            while (*q && *q != ' ') q++;
            fld++;
        }
        uint64_t ticks = static_cast<uint64_t>(ut + st);
        auto &tr = tracked[tid];
        uint64_t dt = (tr.gen > 0 && ticks >= tr.last_ticks) ? (ticks - tr.last_ticks) : 0;
        tr.last_ticks = ticks;
        const bool first_seen = (tr.gen == 0);
        tr.gen = tick_gen;
        const uint64_t pct = (dt * 100000ULL) / (static_cast<uint64_t>(hz) * elapsed_ms);

        if (tid == main_pid || comm == "RenderThread" || comm == "s2a-vk-record") {
            heavy_tids.push_back(tid);
            total_heavy_pct += pct;
            if (pct > max_single_pct) max_single_pct = pct;
            continue;
        }
        const bool is_nx = (comm.rfind("nx-", 0) == 0);
        if (!is_nx) {
            if (pct >= 20) {
                heavy_tids.push_back(tid);
                total_heavy_pct += pct;
                if (pct > max_single_pct) max_single_pct = pct;
            } else {
                light_tids.push_back(tid);
            }
            continue;
        }
        if (first_seen) {
            heavy_tids.push_back(tid);
            total_heavy_pct += 10;
            continue;
        }
        if (tr.tier == 0) {
            const uint64_t promo_pct = p.active_2tier_oryon ? 5ULL : 8ULL;
            if (pct >= promo_pct) {
                tr.cool_ticks = 0;
                heavy_tids.push_back(tid);
                total_heavy_pct += (pct / 2 + 1);
                if (pct > max_single_pct) max_single_pct = pct;
            } else {
                light_tids.push_back(tid);
            }
        } else {
            if (pct <= 2) {
                if (++tr.cool_ticks >= (p.active_2tier_oryon ? 8 : 4)) {
                    light_tids.push_back(tid);
                } else {
                    heavy_tids.push_back(tid);
                    total_heavy_pct += pct;
                }
            } else {
                tr.cool_ticks = 0;
                heavy_tids.push_back(tid);
                total_heavy_pct += pct;
                if (pct > max_single_pct) max_single_pct = pct;
            }
        }
    }
    closedir(dir);
    for (auto it = tracked.begin(); it != tracked.end(); ) {
        if (it->second.gen != tick_gen) it = tracked.erase(it);
        else ++it;
    }

    const uint64_t wide_enter = p.active_2tier_oryon ? 280ULL : 235ULL;
    const uint64_t wide_exit = p.active_2tier_oryon ? 210ULL : 180ULL;
    const bool single_sat = p.active_2tier_oryon && (max_single_pct >= 72ULL);
    const bool want_wide = !p.mid_all_cpus.empty() && (in_boot || present_stalled || single_sat || total_heavy_pct > wide_enter);

    if (!wide_active) {
        if (want_wide) {
            wide_active = true;
            wide_cool = 0;
        }
    } else {
        if (!in_boot && !present_stalled && max_single_pct < 60ULL && total_heavy_pct < wide_exit) {
            if (++wide_cool >= 5) {
                wide_active = false;
                wide_cool = 0;
            }
        } else {
            wide_cool = 0;
        }
    }
    g_cap_wide_active.store(wide_active, std::memory_order_relaxed);
    g_cap_fast_poll.store(in_boot || present_stalled || wide_active, std::memory_order_relaxed);

    const auto &heavy_cpus = wide_active ? p.mid_all_cpus : p.mid_a_cpus;
    const int heavy_tier = wide_active ? 2 : 1;
    for (pid_t tid : heavy_tids) {
        auto &tr = tracked[tid];
        if (tr.tier != heavy_tier) {
            apply_cpu_list_tid(tid, heavy_cpus, false);
            tr.tier = heavy_tier;
        }
    }
    for (pid_t tid : light_tids) {
        auto &tr = tracked[tid];
        if (tr.tier != 0) {
            apply_cpu_list_tid(tid, p.little_cpus, false);
            tr.tier = 0;
        }
    }
    if ((int)heavy_tids.size() != last_heavy || (int)light_tids.size() != last_light || (int)wide_active != last_wide) {
        last_heavy = (int)heavy_tids.size(); last_light = (int)light_tids.size(); last_wide = (int)wide_active;
        placement_log("[s2a-capacity] %s: heavy=%d (%llu%% max1=%llu%%) on %s, light=%d on %s (boot=%d stall=%d burst=%s prime=%s)",
                      p.active_2tier_oryon ? "oryon2-v4" : "sd8g3-v4",
                      last_heavy, (unsigned long long)total_heavy_pct, (unsigned long long)max_single_pct,
                      ids_string(heavy_cpus).c_str(),
                      last_light, ids_string(p.little_cpus).c_str(),
                      (int)in_boot, (int)present_stalled,
                      wide_active ? "active" : "parked",
                      (p.active_2tier_oryon && wide_active) ? "unparked" : "parked");
    }
}
#endif
extern "C" void s2a_capacity_pin_guest_cluster(void) {
    const auto &p = cluster_plan();
    if (!p.ready || (!p.active_4tier && !p.active_2tier_oryon)) return;
    if (g_cap_wide_active.load(std::memory_order_relaxed) && !p.mid_all_cpus.empty()) {
        apply_cpu_list_self(p.mid_all_cpus);
    } else {
        apply_cpu_list_self(p.mid_a_cpus.empty() ? p.guest_cpus : p.mid_a_cpus);
    }
}
extern "C" void s2a_capacity_pin_little(void) {
    const auto &p = cluster_plan();
    if (p.ready && !p.little_cpus.empty()) apply_cpu_list_self(p.little_cpus);
}
extern "C" void s2a_capacity_child(void) {
    if(!enabled()) return;
    std::lock_guard<std::mutex> lock(mu);
    pid_t tid=static_cast<pid_t>(syscall(SYS_gettid));
    for(int i=0;i<2;++i) {
        Slot &s=slots[i]; if(!s.applied || s.tid==tid || !s.bytes) continue;
        cpu_set_t *cur=static_cast<cpu_set_t *>(std::malloc(s.bytes)); if(!cur) return;
        if(!sched_getaffinity(tid,s.bytes,cur) && CPU_EQUAL_S(s.bytes,cur,s.preferred)) {
            const auto &cp_ = cluster_plan();
            if (cp_.ready && (cp_.active_4tier || cp_.active_2tier_oryon)) {
                const auto &dst_ = (g_cap_wide_active.load(std::memory_order_relaxed) && !cp_.mid_all_cpus.empty()) ? cp_.mid_all_cpus : (cp_.mid_a_cpus.empty() ? cp_.guest_cpus : cp_.mid_a_cpus);
                apply_cpu_list_tid(tid, dst_, false);
            } else {
                int rc=sched_setaffinity(tid,s.bytes,s.original);
                debug_log("[s2a-capacity] child tid=%d inherited role=%d mask=%s widened=%s errno=%d\n",tid,i,mask_string(s.preferred,s.bytes).c_str(),mask_string(s.original,s.bytes).c_str(),rc?errno:0);
            }
            std::free(cur); return;
        }
        std::free(cur);
    }
}
extern "C" void s2a_capacity_leave(int role) {
    if (role<0 || role>1) return;
    std::unique_lock<std::mutex> lock(mu);
    Slot &s=slots[role];
    if (s.tid!=syscall(SYS_gettid)) return;
    restore(s,role,true); s={}; role_thread=false;
    if (!slots[0].tid && !slots[1].tid) stop_sampling(lock);
}
extern "C" void s2a_capacity_foreground(int fg) {
    std::lock_guard<std::mutex> lock(mu);
    if (stopping || foreground==(fg!=0)) return;
    foreground=fg!=0;
    for (int i=0;i<2;++i) {
        if (foreground) apply(slots[i],i); else restore(slots[i],i,true);
    }
    sample_cv.notify_all();
}
// 诊断只低频观察线程掩码；枚举不是原子快照，退出/权限/长度上限均明确报不完整。
static void sample_thread_masks() {
    if (!s2a_debug_entries_open()) return;
    const char *v=std::getenv("S2A_DEBUG_CAPACITY_AFFINITY");
    if (!v || (std::strcmp(v,"0") && std::strcmp(v,"1") && std::strcmp(v,"split") && std::strcmp(v,"split2") && std::strcmp(v,"top2grp"))) return;
    static long long last=0;
    long long begin=boot_us(); if(begin<0 || (last && begin-last<15000000LL)) return; last=begin;
    try {
        auto snap=s2a::read_affinity_snapshot("/proc/self/task");
        debug_log("[s2a-capacity-threads] begin=%lld seen=%u records=%zu errors=%u truncated=%d\n",begin,snap.seen,snap.records.size(),snap.errors,snap.truncated);
        size_t groups=0;
        std::string group;
        for(const auto &record:snap.records) {
            std::string original="unknown", coverage="unknown";
            {
                std::lock_guard<std::mutex> lock(mu);
                for(int i=0;i<2;++i) if(slots[i].applied && slots[i].tid==static_cast<pid_t>(record.tid)) {
                    original=mask_string(slots[i].original,slots[i].bytes); coverage=i==0?"role0":"role1";
                }
                auto it=wrapped_original.find(static_cast<pid_t>(record.tid));
                if(it!=wrapped_original.end()) { original=it->second; coverage="wrapped"; }
            }
            std::string item=std::to_string(record.tid)+":"+record.name+":"+record.mask+":"+original+":"+coverage+";";
            if (!group.empty() && group.size()+item.size()>1024) {
                debug_log("[s2a-capacity-threads] sample=%lld group=%zu entries=%s\n",begin,groups++,group.c_str()); group.clear();
            }
            group+=item;
        }
        if (!group.empty()) debug_log("[s2a-capacity-threads] sample=%lld group=%zu entries=%s\n",begin,groups++,group.c_str());
        debug_log("[s2a-capacity-threads] end=%lld sample=%lld records=%zu groups=%zu\n",boot_us(),begin,snap.records.size(),groups);
    } catch (...) { debug_log("[s2a-capacity-threads] sample=%lld error=allocation\n",begin); }
}
extern "C" void s2a_capacity_check(void) {
    sample_thread_masks();
    if(!enabled())return;
    std::lock_guard<std::mutex> lock(mu);
    for (int role=0;role<2;++role) check_placement(role);
}

extern "C" void s2a_capacity_stop(void) {
    std::unique_lock<std::mutex> lock(mu);
    stopping=true; foreground=false;
    for (int i=0;i<2;++i) restore(slots[i],i,true);
    stop_sampling(lock);
}

#if defined(S2A_CAPACITY_WRAP)
// Linker --wrap covers references in this shared object's own objects / static
// archives; calls made wholly inside separately loaded libraries are unknown.
struct ChildAffinity {
    void *(*start)(void *);
    void *arg;
    size_t bytes;
    cpu_set_t *original;
    cpu_set_t *preferred;
};
extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
static void forget_wrapped(void *tracked) {
    if (!tracked) return;
    std::lock_guard<std::mutex> lock(mu);
    wrapped_original.erase(static_cast<pid_t>(syscall(SYS_gettid)));
}
static void *child_entry(void *raw) {
    ChildAffinity *c=static_cast<ChildAffinity *>(raw);
    void *(*start)(void *)=c->start; void *arg=c->arg;
    pid_t tid=static_cast<pid_t>(syscall(SYS_gettid));
    cpu_set_t *actual=static_cast<cpu_set_t *>(std::malloc(c->bytes));
    int error=0; const char *result="skipped"; bool have_actual=false;
    bool tracked = false;
    const bool diagnostics = s2a_debug_entries_open();
    std::string inherited="unknown";
    if (!actual) error=ENOMEM;
    else if (sched_getaffinity(tid,c->bytes,actual)) error=errno;
    else {
        have_actual=true;
        if (diagnostics) { try { inherited=mask_string(actual,c->bytes); } catch (...) {} }
        if (CPU_EQUAL_S(c->bytes,actual,c->preferred)) {
            if (sched_setaffinity(tid,c->bytes,c->original)) error=errno;
            else if (sched_getaffinity(tid,c->bytes,actual)) { error=errno; have_actual=false; }
            else if (!CPU_EQUAL_S(c->bytes,actual,c->original)) error=EAGAIN;
            else result="restored";
        } else if (CPU_EQUAL_S(c->bytes,actual,c->original)) result="already-original";
        else error=EAGAIN; // Another actor changed the inherited mask; do not overwrite.
    }
    if (diagnostics) try {
        std::string original=mask_string(c->original,c->bytes);
        std::string current=have_actual ? mask_string(actual,c->bytes) : "unknown";
        { std::lock_guard<std::mutex> lock(mu); wrapped_original[tid]=original; tracked=true; }
        debug_log("[s2a-capacity-child] tid=%d boot_us=%lld original=%s inherited=%s actual=%s result=%s errno=%d\n",tid,boot_us(),original.c_str(),inherited.c_str(),current.c_str(),result,error);
    } catch (...) { debug_log("[s2a-capacity-child] tid=%d error=allocation\n",tid); }
    std::free(actual); CPU_FREE(c->original); CPU_FREE(c->preferred); std::free(c);
    void *returned;
    pthread_cleanup_push(forget_wrapped,tracked ? reinterpret_cast<void *>(1) : nullptr);
    returned=start(arg);
    pthread_cleanup_pop(1);
    return returned;
}
extern "C" int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    if (!role_thread || std::strcmp(capacity_mode(),"split2")) return __real_pthread_create(thread,attr,start,arg);
    ChildAffinity *child=nullptr; bool role_found=false;
    {
        std::lock_guard<std::mutex> lock(mu);
        pid_t tid=static_cast<pid_t>(syscall(SYS_gettid));
        for (auto &s:slots) if(s.applied && s.tid==tid) {
            role_found=true;
            child=static_cast<ChildAffinity *>(std::calloc(1,sizeof(*child)));
            if (!child) break;
            child->bytes=s.bytes; child->original=CPU_ALLOC(s.bytes*8); child->preferred=CPU_ALLOC(s.bytes*8);
            if (!child->original || !child->preferred) { if(child->original)CPU_FREE(child->original); if(child->preferred)CPU_FREE(child->preferred); std::free(child); child=nullptr; break; }
            std::memcpy(child->original,s.original,s.bytes); std::memcpy(child->preferred,s.preferred,s.bytes);
            child->start=start; child->arg=arg; break;
        }
    }
    if(!child) { if(role_found) debug_log("[s2a-capacity-child] error=capture-allocation\n"); return __real_pthread_create(thread,attr,start,arg); }
    int rc=__real_pthread_create(thread,attr,child_entry,child);
    if(rc) { CPU_FREE(child->original); CPU_FREE(child->preferred); std::free(child); }
    return rc;
}
#endif

#if defined(S2A_CAPACITY_WRAP)
namespace {
struct WideCall {
    int (*operation)(void *); void *argument; size_t bytes; pid_t caller;
    cpu_set_t *original; cpu_set_t *preferred;
    std::mutex lock; std::condition_variable done_cv;
    bool done=false; int status=0; int result=0;
};
void *wide_call_worker(void *raw) {
    WideCall *job=static_cast<WideCall *>(raw);
    pid_t tid=static_cast<pid_t>(syscall(SYS_gettid));
    cpu_set_t *actual=static_cast<cpu_set_t *>(std::malloc(job->bytes));
    int error=0;
    if (!actual) error=ENOMEM;
    else if (sched_getaffinity(tid,job->bytes,actual)) error=errno;
    else if (CPU_EQUAL_S(job->bytes,actual,job->preferred)) {
        if (sched_setaffinity(tid,job->bytes,job->original) || sched_getaffinity(tid,job->bytes,actual)) error=errno;
        else if (!CPU_EQUAL_S(job->bytes,actual,job->original)) error=EAGAIN;
    } else if (!CPU_EQUAL_S(job->bytes,actual,job->original)) error=EAGAIN;
    if (!error) {
        try {
            std::string original=mask_string(job->original,job->bytes);
            debug_log("[s2a-capacity-call] caller=%d tid=%d boot_us=%lld original=%s actual=%s ready=verified\n",job->caller,tid,boot_us(),original.c_str(),original.c_str());
        } catch (...) { debug_log("[s2a-capacity-call] caller=%d tid=%d ready=verified mask=allocation-error\n",job->caller,tid); }
        job->result=job->operation(job->argument);
    } else debug_log("[s2a-capacity-call] caller=%d tid=%d ready=failed errno=%d\n",job->caller,tid,error);
    std::free(actual);
    { std::lock_guard<std::mutex> lock(job->lock); job->status=error; job->done=true; job->done_cv.notify_one(); }
    return nullptr;
}
}
extern "C" int s2a_capacity_call_wide(int (*operation)(void *), void *argument, int *result) {
    if (!role_thread || std::strcmp(capacity_mode(),"split2")) return 0;
    if (!operation || !result) return -EINVAL;
    WideCall job{}; job.operation=operation; job.argument=argument;
    pid_t caller=static_cast<pid_t>(syscall(SYS_gettid)); job.caller=caller;
    {
        std::lock_guard<std::mutex> lock(mu);
        for (auto &s:slots) if (s.applied && s.tid==caller) {
            job.bytes=s.bytes; job.original=CPU_ALLOC(s.bytes*8); job.preferred=CPU_ALLOC(s.bytes*8);
            if (!job.original || !job.preferred) { if(job.original)CPU_FREE(job.original); if(job.preferred)CPU_FREE(job.preferred); return -ENOMEM; }
            std::memcpy(job.original,s.original,s.bytes); std::memcpy(job.preferred,s.preferred,s.bytes); break;
        }
    }
    if (!job.original) { debug_log("[s2a-capacity-call] caller=%d boot_us=%lld skip=not-role\n",caller,boot_us()); return 0; }
    debug_log("[s2a-capacity-call] caller=%d boot_us=%lld action=helper\n",caller,boot_us());
    // The argument is stack-owned until the worker signals completion. Disable
    // pthread cancellation for this interval so it cannot outlive the caller.
    int error=0;
#if !defined(__ANDROID__)
    // Android bionic has no pthread cancellation API.
    int old_cancel=0; error=pthread_setcancelstate(PTHREAD_CANCEL_DISABLE,&old_cancel);
    if (error) { CPU_FREE(job.original); CPU_FREE(job.preferred); return -error; }
#endif
    pthread_t thread; error=__real_pthread_create(&thread,nullptr,wide_call_worker,&job);
    if (!error) {
        { std::unique_lock<std::mutex> lock(job.lock); job.done_cv.wait(lock,[&job]{ return job.done; }); }
        int join_error=pthread_join(thread,nullptr);
        if(join_error) { debug_log("[s2a-capacity-call] caller=%d join_errno=%d\n",caller,join_error); pthread_detach(thread); }
        error=job.status; if(!error) *result=job.result;
    }
    CPU_FREE(job.original); CPU_FREE(job.preferred);
#if !defined(__ANDROID__)
    pthread_setcancelstate(old_cancel,nullptr);
#endif
    return error ? -error : 1;
}
#else
extern "C" int s2a_capacity_call_wide(int (*)(void *), void *, int *) { return 0; }
#endif
