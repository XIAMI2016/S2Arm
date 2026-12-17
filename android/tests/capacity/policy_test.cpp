#include "../../native/capacity_policy.h"
#include <cassert>
#include <sched.h>
using s2a::CpuCapacity;
int main() {
    using s2a::highest_capacity_cpus;
    assert(highest_capacity_cpus({}).empty());
    assert(highest_capacity_cpus({{2,512},{7,0}}).empty());
    assert(highest_capacity_cpus({{2,512},{7,512}}).empty());
    assert((highest_capacity_cpus({{1,700},{6,1000},{7,1000},{18,100}})==std::vector<unsigned>{6,7}));
    assert((highest_capacity_cpus({{123,1024},{2,128},{88,1024}})==std::vector<unsigned>{123,88}));
    using s2a::capacity_cpus;
    const std::vector<CpuCapacity> three{{0,256},{1,512},{6,1024},{7,1024}};
    const std::vector<CpuCapacity> single_top{{0,200},{1,200},{2,200},{3,200},{4,838},{5,838},{6,838},{7,1024}};
    for (const char *mode : {"split", "split2"}) {
        assert((capacity_cpus(single_top,mode,1)==std::vector<unsigned>{4,5,6}));
        assert((capacity_cpus(single_top,mode,0)==std::vector<unsigned>{7}));
    }
    assert((capacity_cpus(three,"split",0)==std::vector<unsigned>{7}));
    assert((capacity_cpus(three,"split",1)==std::vector<unsigned>{1}));
    assert((capacity_cpus(three,"split2",1)==std::vector<unsigned>{1}));
    const std::vector<CpuCapacity> four{{2,200},{1,200},{0,200},{3,500},{4,500},{6,800},{5,800},{7,1024}};
    assert((capacity_cpus(four,"split",1)==std::vector<unsigned>{5,6}));
    for (int role : {0,1}) assert(capacity_cpus({{1,512},{7,512}},"split",role).empty());
    // Another complete topology with a shared highest tier.
    const std::vector<CpuCapacity> restricted{{0,200},{4,838},{5,838},{6,838}};
    assert((capacity_cpus(restricted,"split",0)==std::vector<unsigned>{6}));
    assert((capacity_cpus(restricted,"split",1)==std::vector<unsigned>{0}));
    const std::vector<CpuCapacity> two_top{{0,792},{1,792},{2,792},{3,792},{4,792},{5,792},{6,1024},{7,1024}};
    assert((capacity_cpus(two_top,"split",0)==std::vector<unsigned>{7}));
    assert((capacity_cpus(two_top,"split",1)==std::vector<unsigned>{0,1,2,3,4,5}));
    assert((capacity_cpus(two_top,"split2",0)==std::vector<unsigned>{7}));
    assert((capacity_cpus(two_top,"split2",1)==std::vector<unsigned>{0,1,2,3,4,5}));
    assert((capacity_cpus(three,"top2grp",0)==std::vector<unsigned>{7,6,1}));
    assert(capacity_cpus({{0,512}},"split",0).empty());
    assert(capacity_cpus({{0,0},{1,512}},"split",0).empty());
    assert(capacity_cpus(three,"bad",0).empty());

    using s2a::is_sd8g3_audio_or_rt_thread;
    // Audio worker and AAudio/AudioTrack callback threads must not be pinned to little cores.
    assert(is_sd8g3_audio_or_rt_thread("AudioRendererMa", SCHED_OTHER));
    assert(is_sd8g3_audio_or_rt_thread("AudioProcessor.", SCHED_OTHER));
    assert(is_sd8g3_audio_or_rt_thread("S2A.AAudio", SCHED_OTHER));
    assert(is_sd8g3_audio_or_rt_thread("AAudio_1", SCHED_OTHER));
    assert(is_sd8g3_audio_or_rt_thread("AudioTrack", SCHED_OTHER));
    assert(is_sd8g3_audio_or_rt_thread("AudioTrackThrea", SCHED_OTHER));
    // Any SCHED_FIFO / SCHED_RR real-time thread must also stay off little cores.
    assert(is_sd8g3_audio_or_rt_thread("worker", SCHED_FIFO));
    assert(is_sd8g3_audio_or_rt_thread("worker", SCHED_RR));
    // Ordinary low-CPU background threads stay on little cores for power savings.
    assert(!is_sd8g3_audio_or_rt_thread("Binder:13385_1", SCHED_OTHER));
    assert(!is_sd8g3_audio_or_rt_thread("FinalizerDaemon", SCHED_OTHER));
    assert(!is_sd8g3_audio_or_rt_thread("", SCHED_OTHER));
    assert(!is_sd8g3_audio_or_rt_thread(nullptr, SCHED_OTHER));
}
