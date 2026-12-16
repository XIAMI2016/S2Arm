#define _GNU_SOURCE 1
#include "../../native/capacity_affinity.h"
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <atomic>
static int configured_cpus = 3;
extern "C" long __real_sysconf(int);
extern "C" long __wrap_sysconf(int name) noexcept {
    return name == _SC_NPROCESSORS_CONF ? configured_cpus : __real_sysconf(name);
}
static std::atomic<unsigned> mask{7};
static std::atomic<int> sets{0}, gets{0}, deny{0}, deny_get{0};
extern "C" int __wrap_sched_getaffinity(pid_t, size_t size, cpu_set_t *out) noexcept {
    ++gets; if(deny_get){errno=EPERM;return -1;} unsigned actual=mask.load(); CPU_ZERO_S(size,out); for(int i=0;i<configured_cpus;++i)if(actual&(1u<<i))CPU_SET_S(i,size,out); return 0;
}
extern "C" int __wrap_sched_setaffinity(pid_t, size_t size, const cpu_set_t *in) noexcept {
    ++sets; if(deny) {errno=EPERM;return -1;} unsigned next=0;for(int i=0;i<configured_cpus;++i)if(CPU_ISSET_S(i,size,in))next|=1u<<i;mask=next;return 0;
}
static void capacity(const char *root, int cpu, int value) {
 char dir[512],path[512];std::snprintf(dir,sizeof(dir),"%s/cpu%d",root,cpu);mkdir(dir,0700);
 std::snprintf(path,sizeof(path),"%s/cpu%d/cpu_capacity",root,cpu);FILE *f=std::fopen(path,"w");assert(f);std::fprintf(f,"%d\n",value);std::fclose(f);
}
int main(int argc,char **argv) {
 char root[]="/tmp/s2a-capacity-XXXXXX";assert(mkdtemp(root));setenv("S2A_TEST_CPU_ROOT",root,1);
 capacity(root,0,256);capacity(root,1,512);capacity(root,2,1024);
 if (argc == 2) {
     if (!std::strcmp(argv[1], "tiers")) {
         configured_cpus = 8;
         for (int cpu=0; cpu<8; ++cpu) capacity(root,cpu,cpu<4 ? 256 : cpu<7 ? 750 : 1024);
         mask = 0xff;
         s2a_capacity_enter(1);
         assert(mask == 0x70 && "recorder must use CPUs 4,5,6");
         s2a_capacity_leave(1);
         assert(mask == 0xff);
         mask = 0x91;  // Only one middle-tier CPU is allowed.
         s2a_capacity_enter(1);
         assert(mask == 0x10);
         s2a_capacity_leave(1);
         assert(mask == 0x91);
         mask = 0x81;  // No middle-tier CPU is available.
         int writes = sets.load();
         s2a_capacity_enter(1);
         s2a_capacity_leave(1);
         assert(mask == 0x81 && sets == writes);
     } else if (!std::strcmp(argv[1], "oryon")) {
         // 6+2 同构两档（同一种核只差主频：3.63 / 4.61 GHz，算力 1024×3.63/4.61≈806）：主线程进 6+2 计划，落在 cpu2-5
         configured_cpus = 8;
         for (int cpu=0; cpu<8; ++cpu) capacity(root,cpu,cpu<6 ? 806 : 1024);
         mask = 0xff;
         s2a_capacity_enter(0);
         assert(mask == 0x3c && "6+2 same-core SoC: main thread must use cpu2-5");
         s2a_capacity_leave(0);
         assert(mask == 0xff);
         // 2 大核 + 6 个小核（小核算力不到大核一半）：核数一样，但不是同构两档，主线程不许挪到小核上
         for (int cpu=0; cpu<6; ++cpu) capacity(root,cpu,400);
         s2a_capacity_enter(0);
         assert((mask & 0x3f) == 0 && mask != 0 && "2 big + 6 little: main thread must stay on the big cores");
         s2a_capacity_leave(0);
         assert(mask == 0xff);
     } else if (!std::strcmp(argv[1], "topology")) {
         mask = 3;  // Highest-capacity CPU 2 is configured but currently unavailable.
         s2a_capacity_enter(1);
         assert(mask == 2 && "recorder must keep the middle tier when the top CPU is unavailable");
         s2a_capacity_leave(1);
         s2a_capacity_enter(0);
         assert(mask == 3 && "main must not promote CPU1 into the missing top tier");
         s2a_capacity_leave(0);
         capacity(root,1,1024); // CPU1 is now in the actual highest tier.
         s2a_capacity_enter(0);
         assert(mask == 2 && "choose the available member of the highest tier");
         s2a_capacity_leave(0);
     } else {
         assert(!std::strcmp(argv[1], "drift"));
         // Both placement policies initially choose CPU2; only restoration is under test.
         capacity(root,1,1024);
         s2a_capacity_enter(0);
         assert(mask == 4);
         mask = 7;
         for (int i=0; i<60 && mask!=4; ++i) usleep(50000);
         assert(mask == 4 && "sampler must reapply the original-to-preferred reset");
         mask = 3;  // An external custom mask belongs to its owner.
         const int writes=sets.load();
         usleep(1500000);
         s2a_capacity_foreground(0);
         s2a_capacity_foreground(1);
         s2a_capacity_leave(0);
         assert(mask == 3 && sets == writes);
     }
     return 0;
 }
 // The production default pins the maximum group even with a stale debug override.
 setenv("S2A_DEBUG_CAPACITY_AFFINITY","split2",1);
 s2a_capacity_enter(0); assert(mask==4 && sets==1); s2a_capacity_leave(0); assert(mask==7 && sets==2);
 capacity(root,0,512);capacity(root,1,1024);
 sets=gets=0; setenv("S2A_TEST_DEBUG_GATE","1",1); s2a_capacity_test_reset_mode();
 setenv("S2A_DEBUG_CAPACITY_AFFINITY","0",1);
 s2a_capacity_enter(0); assert(sets==0);s2a_capacity_leave(0);
 setenv("S2A_DEBUG_CAPACITY_AFFINITY","1",1); s2a_capacity_test_reset_mode();
 s2a_capacity_enter(0);assert(mask==6 && sets==1);
 s2a_capacity_foreground(0);assert(mask==7 && sets==2);
 s2a_capacity_foreground(1);assert(mask==6 && sets==3);
 s2a_capacity_leave(0);assert(mask==7 && sets==4);
 // Unknown roles and denied calls must not affect other threads.
 s2a_capacity_enter(2);assert(sets==4);deny=1;s2a_capacity_enter(1);assert(mask==7 && sets==5);s2a_capacity_leave(1);deny=0;
 s2a_capacity_enter(0);assert(sets==5 && mask==7);s2a_capacity_leave(0);s2a_capacity_test_reset_mode();
 deny_get=1;s2a_capacity_enter(0);s2a_capacity_leave(0);deny_get=0;
 s2a_capacity_enter(0);assert(sets==5 && mask==7);s2a_capacity_leave(0);s2a_capacity_test_reset_mode();
 // An external mask change is detected and is never overwritten during pause.
 s2a_capacity_enter(1);assert(mask==6);mask=3;int before=sets;s2a_capacity_check();s2a_capacity_foreground(0);assert(mask==3 && sets==before);s2a_capacity_leave(1);
 // Missing capacity / equal capacities mean no placement.
 s2a_capacity_foreground(1);mask=7;capacity(root,1,512);capacity(root,2,512);before=sets;s2a_capacity_enter(0);assert(sets==before && mask==7);s2a_capacity_leave(0);s2a_capacity_test_reset_mode();
 char missing[512];std::snprintf(missing,sizeof(missing),"%s/cpu1/cpu_capacity",root);assert(unlink(missing)==0);
 before=sets;s2a_capacity_enter(0);assert(sets==before && mask==7);s2a_capacity_leave(0);s2a_capacity_test_reset_mode();
 // Only one allowed CPU is insufficient for split and must leave the mask unchanged.
 capacity(root,1,512); mask=1; before=sets;
 setenv("S2A_DEBUG_CAPACITY_AFFINITY","split",1);s2a_capacity_test_reset_mode();
 s2a_capacity_enter(0);assert(mask==1 && sets==before);s2a_capacity_leave(0);s2a_capacity_test_reset_mode();
 // A homogeneous allowed set is a no-op, and cannot latch off a later heterogeneous set.
 capacity(root,0,512);capacity(root,1,512);capacity(root,2,512);mask=7;
 s2a_capacity_enter(0);assert(mask==7);s2a_capacity_leave(0);
 capacity(root,0,256);capacity(root,1,512);capacity(root,2,1024);
 s2a_capacity_enter(0);assert(mask==4);s2a_capacity_leave(0);
 s2a_capacity_enter(1);assert(mask==2);s2a_capacity_leave(1);
 capacity(root,1,1024);
 s2a_capacity_enter(0);assert(mask==4);s2a_capacity_leave(0);assert(mask==7);
 s2a_capacity_enter(1);assert(mask==1);s2a_capacity_leave(1);assert(mask==7);
 capacity(root,1,512);
 setenv("S2A_DEBUG_CAPACITY_AFFINITY","top2grp",1);s2a_capacity_test_reset_mode();s2a_capacity_enter(0);assert(mask==6);
 s2a_capacity_check();s2a_capacity_stop();assert(mask==7);before=sets;
 s2a_capacity_foreground(1);assert(mask==7 && sets==before);s2a_capacity_leave(0);
 return 0;
}
