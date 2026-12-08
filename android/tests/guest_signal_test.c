#include "guest_signal.h"
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#ifndef PR_SET_PAC_ENABLED_KEYS
#define PR_SET_PAC_ENABLED_KEYS 60
#endif
#ifndef PR_GET_PAC_ENABLED_KEYS
#define PR_GET_PAC_ENABLED_KEYS 61
#endif

struct pac_fake_state {
    unsigned long keys;
    int get_errno;
    int set_errno;
    int get_calls;
    int set_calls;
    unsigned long last_mask;
    unsigned long last_val;
};
static __thread struct pac_fake_state g_pac_fake;

static int fake_pac_prctl(int option, unsigned long arg2, unsigned long arg3,
                          unsigned long arg4, unsigned long arg5) {
    (void)arg4; (void)arg5;
    if (option == PR_GET_PAC_ENABLED_KEYS) {
        g_pac_fake.get_calls++;
        if (g_pac_fake.get_errno) { errno = g_pac_fake.get_errno; return -1; }
        return (int)g_pac_fake.keys;
    }
    if (option == PR_SET_PAC_ENABLED_KEYS) {
        g_pac_fake.set_calls++;
        g_pac_fake.last_mask = arg2;
        g_pac_fake.last_val = arg3;
        if (g_pac_fake.set_errno) { errno = g_pac_fake.set_errno; return -1; }
        g_pac_fake.keys = (g_pac_fake.keys & ~arg2) | (arg3 & arg2);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

static void *pac_child_thread(void *arg) {
    int *ok = arg;
    g_pac_fake = (struct pac_fake_state){.keys = 0x05};
    int rc = s2a_android_guest_pac_disable();
    int after_disable = (rc == 0 && g_pac_fake.keys == 0 && g_pac_fake.set_calls == 1);
    s2a_android_guest_pac_restore();
    int after_restore = (g_pac_fake.keys == 0x05 && g_pac_fake.set_calls == 2);
    *ok = after_disable && after_restore;
    return NULL;
}

static void test_guest_pac_lifecycle(void) {
    s2a_android_guest_pac_set_prctl_for_test(fake_pac_prctl);

    // 1. All 4 keys enabled (Android 16 SM8650 default 0x0f): disable clears all, idempotent, restore puts 0x0f back.
    g_pac_fake = (struct pac_fake_state){.keys = 0x0f};
    CHECK(s2a_android_guest_pac_disable() == 0);
    CHECK(g_pac_fake.keys == 0 && g_pac_fake.set_calls == 1 && g_pac_fake.last_mask == 0x0f && g_pac_fake.last_val == 0);
    CHECK(s2a_android_guest_pac_disable() == 0);
    CHECK(g_pac_fake.keys == 0 && g_pac_fake.set_calls == 1);

    // 2. Thread isolation: child thread toggles its own __thread PAC state without disturbing parent's saved 0x0f.
    pthread_t th;
    int child_ok = 0;
    CHECK(pthread_create(&th, NULL, pac_child_thread, &child_ok) == 0);
    CHECK(pthread_join(th, NULL) == 0 && child_ok == 1);
    CHECK(g_pac_fake.keys == 0);

    s2a_android_guest_pac_restore();
    CHECK(g_pac_fake.keys == 0x0f && g_pac_fake.set_calls == 2 && g_pac_fake.last_mask == 0x0f && g_pac_fake.last_val == 0x0f);
    s2a_android_guest_pac_restore();
    CHECK(g_pac_fake.set_calls == 2);

    // 3. CPU/kernel without PAC (PR_GET_PAC_ENABLED_KEYS -> EINVAL): no-op, returns 0.
    g_pac_fake = (struct pac_fake_state){.get_errno = EINVAL};
    CHECK(s2a_android_guest_pac_disable() == 0 && g_pac_fake.set_calls == 0);
    s2a_android_guest_pac_restore();
    CHECK(g_pac_fake.set_calls == 0);

    // 4. Kernel rejects PR_SET_PAC_ENABLED_KEYS (EPERM): surfaces errno, does not arm restore.
    g_pac_fake = (struct pac_fake_state){.keys = 0x0f, .set_errno = EPERM};
    CHECK(s2a_android_guest_pac_disable() == EPERM && g_pac_fake.keys == 0x0f && g_pac_fake.set_calls == 1);
    s2a_android_guest_pac_restore();
    CHECK(g_pac_fake.set_calls == 1);

    s2a_android_guest_pac_set_prctl_for_test(NULL);
}

static volatile uintptr_t handler_sp;
static void on_usr2(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si; (void)uc;
    volatile int here = 0;
    handler_sp = (uintptr_t)&here;
}

int main(void) {
    stack_t cur;
    CHECK(s2a_android_altstack_init() == 0 && s2a_android_altstack_init() == 0);
    CHECK(sigaltstack(NULL, &cur) == 0 && !(cur.ss_flags & SS_DISABLE) && cur.ss_size == S2A_ALTSTACK_SIZE);

    // A handler installed through the helper runs on the guest alternate stack.
    struct sigaction old;
    CHECK(s2a_android_sigaction(SIGUSR2, on_usr2, &old) == 0);
    raise(SIGUSR2);
    CHECK(handler_sp >= (uintptr_t)cur.ss_sp && handler_sp < (uintptr_t)cur.ss_sp + cur.ss_size);

    // The audit names a handler without SA_ONSTACK and stops naming it once fixed.
    char list[256], want[16];
    struct sigaction plain;
    memset(&plain, 0, sizeof plain);
    plain.sa_sigaction = on_usr2; plain.sa_flags = SA_SIGINFO; sigemptyset(&plain.sa_mask);
    CHECK(sigaction(SIGUSR1, &plain, NULL) == 0);
    snprintf(want, sizeof want, "%d", SIGUSR1);
    CHECK(s2a_android_signal_audit(list, sizeof list) >= 1 && strstr(list, want));
    CHECK(s2a_android_sigaction(SIGUSR1, on_usr2, NULL) == 0);
    s2a_android_signal_audit(list, sizeof list);
    CHECK(!strstr(list, want));

    // The census lists both handlers with their owner (this test binary) and SA_ONSTACK; signals
    // nobody holds (SIGURG here) are not listed.
    char census[2048];
    CHECK(s2a_android_signal_census(census, sizeof census) >= 2);
    CHECK(strstr(census, "12 USR2 guest_signal_test onstack") && strstr(census, "10 USR1 guest_signal_test onstack"));
    CHECK(!strstr(census, "23 URG"));

    // Guest entry blocks handlers without SA_ONSTACK, but never a fault signal.
    struct sigaction old_segv;
    struct sigaction old_rt8;
    CHECK(sigaction(SIGUSR1, &plain, NULL) == 0 && sigaction(SIGSEGV, &plain, &old_segv) == 0);
    CHECK(sigaction(32 + 8, &plain, &old_rt8) == 0);   // bionic run-on-all-threads number
    char kept[64];
    CHECK(s2a_android_guest_sigmask(kept, sizeof kept) >= 1 && !strstr(kept, want));   // glibc blocks what is asked
    sigset_t mask;
    CHECK(pthread_sigmask(SIG_BLOCK, NULL, &mask) == 0);
    CHECK(sigismember(&mask, SIGUSR1) == 1 && sigismember(&mask, SIGUSR2) == 0 && sigismember(&mask, SIGSEGV) == 0);
    CHECK(sigismember(&mask, 32 + 8) == 0);
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(32 + 8, &old_rt8, NULL);
    sigprocmask(SIG_UNBLOCK, &mask, NULL);

    // Without SA_ONSTACK the handler runs on the thread's own stack (the hazard).
    CHECK(sigaction(SIGUSR2, &plain, NULL) == 0);
    handler_sp = 0;
    raise(SIGUSR2);
    CHECK(handler_sp && !(handler_sp >= (uintptr_t)cur.ss_sp && handler_sp < (uintptr_t)cur.ss_sp + cur.ss_size));

    // A runtime that copies SA_ONSTACK from the previous handler (as .NET's
    // AddSignalHandler does) keeps it once the host prepared SIGRTMIN first.
    // exec preserves ignored dispositions: a test runner/container may inherit
    // SIG_IGN here. Establish this case's default-handler precondition explicitly.
    struct sigaction inherited_rt, default_rt, prev, mine, rt;
    CHECK(sigaction(SIGRTMIN, NULL, &inherited_rt) == 0);
    memset(&default_rt, 0, sizeof default_rt);
    default_rt.sa_handler = SIG_DFL;
    sigemptyset(&default_rt.sa_mask);
    CHECK(sigaction(SIGRTMIN, &default_rt, NULL) == 0);
    CHECK(s2a_android_runtime_signals_prepare() == 0 && sigaction(SIGRTMIN, NULL, &prev) == 0 && (prev.sa_flags & SA_ONSTACK));
    memset(&mine, 0, sizeof mine);
    mine.sa_sigaction = on_usr2; mine.sa_flags = SA_RESTART | SA_SIGINFO; sigemptyset(&mine.sa_mask);
    if (prev.sa_flags & SA_ONSTACK) { mine.sa_flags |= SA_ONSTACK; mine.sa_mask = prev.sa_mask; }
    CHECK(sigaction(SIGRTMIN, &mine, NULL) == 0 && sigaction(SIGRTMIN, NULL, &rt) == 0 && (rt.sa_flags & SA_ONSTACK));
    handler_sp = 0;
    raise(SIGRTMIN);
    CHECK(handler_sp >= (uintptr_t)cur.ss_sp && handler_sp < (uintptr_t)cur.ss_sp + cur.ss_size);
    CHECK(s2a_android_runtime_signals_prepare() == 0);   // something installed: left alone
    CHECK(sigaction(SIGRTMIN, NULL, &rt) == 0 && rt.sa_sigaction == on_usr2);

    // An explicitly ignored signal is also an existing disposition, not an
    // invitation to install our handler. Preserve that policy and the caller's state.
    struct sigaction ignored_rt = default_rt;
    ignored_rt.sa_handler = SIG_IGN;
    CHECK(sigaction(SIGRTMIN, &ignored_rt, NULL) == 0);
    CHECK(s2a_android_runtime_signals_prepare() == 0);
    CHECK(sigaction(SIGRTMIN, NULL, &rt) == 0 && rt.sa_handler == SIG_IGN);
    CHECK(sigaction(SIGRTMIN, &inherited_rt, NULL) == 0);

    s2a_android_altstack_free();
    CHECK(sigaltstack(NULL, &cur) == 0 && (cur.ss_flags & SS_DISABLE));
    sigaction(SIGUSR2, &old, NULL);
    test_guest_pac_lifecycle();
    if (failures) return 1;
    puts("guest signal stack: ok");
    return 0;
}
