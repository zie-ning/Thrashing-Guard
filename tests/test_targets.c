/*
 * test_targets.c - 후보 프로세스 표와 스캔 스레드 단위 테스트
 *
 * 임시 폴더의 가짜 /proc에 잠든 자식들의 PID로 항목을 만든다(fakeproc.h).
 */
#include <errno.h>
#include <sys/resource.h>

#include "fakeproc.h"
#include "fault.h"
#include "procinfo.h"
#include "scanner.h"
#include "targets.h"

#define NKIDS 38
#define APP "/system.slice/app.service"

static char root[64];
static int proc_fd;
static pid_t kids[NKIDS];

static void mk(int i, long anon_kib)
{
    fp_proc(root, kids[i], "app", anon_kib, APP, 0);
}

static void rm(int i)
{
    fp_rm(root, kids[i]);
}

static const struct tg_target *get(const struct tg_targets *t, int i)
{
    return tg_targets_find(t, (uint64_t)kids[i]);
}

static bool fd_open(int fd)
{
    return fd >= 0 && fcntl(fd, F_GETFD) != -1;
}

static const char *status_path(int i)
{
    static char p[64];

    snprintf(p, sizeof(p), "%ld/status", (long)kids[i]);
    return p;
}

static void test_rebuild_basic(void)
{
    struct tg_targets x;
    const struct tg_target *a;
    char p[128];

    mk(0, 1000);
    mk(1, 2000);
    mk(2, -1); /* 익명 메모리가 없다: 커널 스레드 */
    snprintf(p, sizeof(p), "%s/meminfo", root);
    fp_write(p, "x");
    fp_run("mkdir -p '%s/sys/1'", root);

    tg_targets_init(&x);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 777) == 0);
    TG_CHECK_EQ_U64(x.n, 2);
    TG_CHECK_EQ_U64(x.skipped, 0);
    TG_CHECK_EQ_U64(x.unopened, 0); /* 후보가 아닌 것은 열지 못한 것으로 세지 않는다 */
    a = get(&x, 0);
    TG_CHECK(a != NULL && get(&x, 1) != NULL && get(&x, 2) == NULL);
    if (a != NULL) {
        TG_CHECK(fd_open(a->pidfd) && fd_open(a->status_fd));
        TG_CHECK_EQ_U64(a->first_seen_ns, 777); /* 처음 담은 것도 유예한다 */
        TG_CHECK_EQ_U64(a->protect, TG_PROTECT_NO);
        TG_CHECK(strcmp(a->comm, "app") == 0);
        TG_CHECK(strcmp(a->unit, "app.service") == 0);
    }
    tg_targets_release(&x, NULL);
    TG_CHECK_EQ_U64(x.n, 0);
    fp_run("rm -r '%s/meminfo' '%s/sys'", root, root);
    rm(0);
    rm(1);
    rm(2);
}

static void test_rebuild_reuse_and_remove(void)
{
    struct tg_targets x;
    struct tg_targets y;
    const struct tg_target *e;
    int a_fd;
    int b_fd;

    mk(0, 1000);
    mk(1, 1000);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 100) == 0);
    a_fd = get(&x, 0)->pidfd;
    b_fd = get(&x, 1)->pidfd;

    /* 1이 끝나고(익명 메모리가 사라진다) 2가 생긴다 */
    fp_status(root, kids[1], "app", -1);
    mk(2, 1000);
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 500) == 0);
    TG_CHECK_EQ_U64(y.n, 2);
    e = get(&y, 0);
    TG_CHECK(e != NULL && e->pidfd == a_fd && e->first_seen_ns == 100);
    e = get(&y, 2);
    TG_CHECK(e != NULL && e->first_seen_ns == 500);
    TG_CHECK(get(&y, 1) == NULL);
    TG_CHECK(fd_open(b_fd)); /* x가 아직 들고 있다 */

    /* x를 다시 만들 때 y에 없는 1의 fd가 닫힌다 */
    TG_CHECK(tg_targets_rebuild(&x, &y, proc_fd, 900) == 0);
    TG_CHECK(!fd_open(b_fd));
    TG_CHECK_EQ_U64(x.n, 2);
    TG_CHECK(get(&x, 0)->pidfd == a_fd && fd_open(a_fd));

    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    TG_CHECK(!fd_open(a_fd));
    for (int i = 0; i < 3; i++)
        rm(i);
}

static void test_rebuild_failure_keeps_cur(void)
{
    struct tg_targets x;
    struct tg_targets y;
    int a_fd;

    mk(0, 1000);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    a_fd = get(&x, 0)->pidfd;
    TG_CHECK(tg_targets_rebuild(&y, &x, -1, 2) == -EBADF);
    TG_CHECK_EQ_U64(y.n, 0);
    TG_CHECK(fd_open(a_fd));
    TG_CHECK_EQ_U64(x.n, 1);
    tg_targets_release(&x, NULL);
    rm(0);
}

/* PID가 재사용되면 새 후보다. 옛 fd를 쓰지 않고 유예도 다시 시작한다 */
static void test_reused_pid_is_new_entry(void)
{
    struct tg_targets x;
    struct tg_targets y;
    const struct tg_target *e;
    int old_fd;

    mk(0, 1000);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    old_fd = get(&x, 0)->status_fd;
    fp_status(root, kids[0], "app", -1); /* 옛 프로세스가 끝나고 */
    rm(0);
    mk(0, 3000); /* 같은 번호로 새 프로세스가 떴다 */
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 5) == 0);
    e = get(&y, 0);
    TG_CHECK(e != NULL && e->status_fd != old_fd && e->first_seen_ns == 5);
    tg_targets_release(&x, &y);
    TG_CHECK(!fd_open(old_fd));
    tg_targets_release(&y, NULL);
    rm(0);
}

/* 잠깐 읽지 못한 것이면 유예를 다시 시작하지 않는다 */
static void test_read_failure_keeps_entry(void)
{
    struct tg_targets x;
    struct tg_targets y;
    const struct tg_target *e;
    int fd;

    mk(0, 1000);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 100) == 0);
    fd = get(&x, 0)->status_fd;
    fault_on(FAULT_PREAD, fd, NULL, ENOMEM);
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 500) == 0);
    e = get(&y, 0);
    TG_CHECK(e != NULL && e->status_fd == fd && e->first_seen_ns == 100);

    fault_on(FAULT_PREAD, fd, NULL, ESRCH); /* 끝난 것이면 뺀다 */
    fp_rm(root, kids[0]);
    TG_CHECK(tg_targets_rebuild(&x, &y, proc_fd, 900) == 0);
    fault_off();
    TG_CHECK_EQ_U64(x.n, 0);
    tg_targets_release(&y, &x);
}

/* 새 후보를 열지 못하면 세고, 다음 스캔에서 열리면 담는다 */
static void test_open_failure_is_counted(void)
{
    static const int errs[] = {ENOMEM, EMFILE, EIO, ENOENT, ESRCH};
    struct tg_targets x;
    struct tg_targets y;

    mk(0, 1000);
    mk(1, 1000);
    tg_targets_init(&x);
    tg_targets_init(&y);
    for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++) {
        fault_on(FAULT_OPENAT, -1, status_path(0), errs[i]);
        TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
        fault_off();
        TG_CHECK_EQ_U64(x.n, 1);
        TG_CHECK(get(&x, 1) != NULL);
        TG_CHECK_EQ_U64(x.unopened, i < 3 ? 1 : 0); /* 뒤의 둘은 끝난 것이다 */
        tg_targets_release(&x, NULL);
    }
    fault_on(FAULT_OPENAT, -1, status_path(0), ENOMEM);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    fault_off();
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 2) == 0);
    TG_CHECK_EQ_U64(y.n, 2);
    TG_CHECK_EQ_U64(y.unopened, 0);
    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    rm(0);
    rm(1);
}

/* 끝난 프로세스의 PID에는 pidfd가 열리지 않는다. 담지 않고, 못 연 것으로도 세지 않는다 */
static void test_dead_pid_is_not_added(void)
{
    struct tg_targets x;
    pid_t p = fp_spawn();

    fp_reap(p);
    fp_proc(root, p, "app", 1000, APP, 0);
    tg_targets_init(&x);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    TG_CHECK_EQ_U64(x.n, 0);
    TG_CHECK_EQ_U64(x.unopened, 0);
    fp_rm(root, p);
}

/* 보호 여부는 스캔마다 다시 본다. 보호 대상도 표에는 담는다 */
static void test_protect_is_refreshed(void)
{
    struct tg_targets x;
    struct tg_targets y;

    mk(0, 1000);
    mk(1, 1000);
    mk(2, 1000);
    fp_cgroup(root, kids[1], "/system.slice/ssh.service");
    fp_cgroup(root, kids[2], "/system.slice/db.service");
    tg_targets_init(&x);
    tg_targets_init(&y);
    x.extra.match = "db.service";
    y.extra.match = "db.service";
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    TG_CHECK_EQ_U64(x.n, 3);
    TG_CHECK_EQ_U64(get(&x, 0)->protect, TG_PROTECT_NO);
    TG_CHECK_EQ_U64(get(&x, 1)->protect, TG_PROTECT_YES);
    TG_CHECK_EQ_U64(get(&x, 2)->protect, TG_PROTECT_YES);

    fp_adj(root, kids[0], -1000);
    fp_cgroup(root, kids[1], "/user.slice/session-1.scope");
    fp_run("rm '%s'/*/cgroup", root);
    fp_cgroup(root, kids[0], APP);
    fp_cgroup(root, kids[1], "/user.slice/session-1.scope");
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 2) == 0);
    TG_CHECK_EQ_U64(get(&y, 0)->protect, TG_PROTECT_YES);
    TG_CHECK_EQ_U64(get(&y, 1)->protect, TG_PROTECT_NO);
    TG_CHECK(strcmp(get(&y, 1)->unit, "session-1.scope") == 0);
    TG_CHECK_EQ_U64(get(&y, 2)->protect, TG_PROTECT_UNKNOWN); /* 살아 있는데 소속을 알 수 없다 */
    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    for (int i = 0; i < 3; i++)
        rm(i);
}

static void test_size_filter(void)
{
    struct tg_targets x;
    struct tg_targets y;

    mk(0, 200);
    mk(1, 99);
    tg_targets_init(&x);
    tg_targets_init(&y);
    x.min_bytes = 100 * 1024;
    y.min_bytes = 100 * 1024;
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 10) == 0);
    TG_CHECK_EQ_U64(x.n, 1);
    TG_CHECK(get(&x, 0) != NULL);

    /* 커지면 담고 그때부터 유예한다. 담은 것은 작아져도 남긴다 */
    fp_status(root, kids[1], "app", 100);
    fp_status(root, kids[0], "app", 1);
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 20) == 0);
    TG_CHECK_EQ_U64(y.n, 2);
    TG_CHECK(get(&y, 1) != NULL && get(&y, 1)->first_seen_ns == 20);
    TG_CHECK(get(&y, 0) != NULL && get(&y, 0)->first_seen_ns == 10);
    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    rm(0);
    rm(1);
}

static void test_overflow(void)
{
    struct tg_targets x;
    struct tg_targets y;

    for (int i = 0; i < 34; i++)
        mk(i, 1000);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    TG_CHECK_EQ_U64(x.n, TG_MAX_TARGETS);
    TG_CHECK_EQ_U64(x.skipped, 2);

    /* 새 후보가 늘어도 기존 32개는 밀려나지 않는다 */
    for (int i = 34; i < 37; i++)
        mk(i, 1000);
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 2) == 0);
    TG_CHECK_EQ_U64(y.n, TG_MAX_TARGETS);
    TG_CHECK_EQ_U64(y.skipped, 5);
    for (uint32_t i = 0; i < TG_MAX_TARGETS; i++)
        TG_CHECK(tg_targets_find(&y, x.t[i].pid) != NULL);
    tg_targets_release(&y, &x);
    tg_targets_release(&x, NULL);
    for (int i = 0; i < 37; i++)
        rm(i);
}

static void test_full_table_drops_small(void)
{
    struct tg_targets x;
    struct tg_targets y;
    const int fresh = TG_MAX_TARGETS;
    int small_fd;

    for (int i = 0; i < TG_MAX_TARGETS; i++)
        mk(i, 100);
    tg_targets_init(&x);
    tg_targets_init(&y);
    x.min_bytes = 100 * 1024;
    y.min_bytes = 100 * 1024;
    TG_CHECK(tg_targets_rebuild(&x, NULL, proc_fd, 1) == 0);
    TG_CHECK_EQ_U64(x.n, TG_MAX_TARGETS);
    small_fd = get(&x, 7)->status_fd;

    /* 크기를 모르는 기존 후보는 원인일 수 있으므로 빼지 않는다 */
    mk(fresh, 500);
    fault_on(FAULT_PREAD, small_fd, NULL, EIO);
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 2) == 0);
    fault_off();
    TG_CHECK(get(&y, 7) != NULL);
    TG_CHECK_EQ_U64(y.skipped, 1);

    /* 7이 작아지면 빼고 새 큰 후보를 담는다 */
    fp_status(root, kids[7], "app", 10);
    TG_CHECK(tg_targets_rebuild(&y, &x, proc_fd, 2) == 0);
    TG_CHECK_EQ_U64(y.n, TG_MAX_TARGETS);
    TG_CHECK_EQ_U64(y.skipped, 0);
    TG_CHECK(get(&y, fresh) != NULL && get(&y, 7) == NULL);
    TG_CHECK(fd_open(small_fd)); /* 옛 표가 아직 들고 있다 */
    TG_CHECK(tg_targets_rebuild(&x, &y, proc_fd, 3) == 0);
    TG_CHECK(!fd_open(small_fd));
    TG_CHECK_EQ_U64(x.n, TG_MAX_TARGETS);

    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    for (int i = 0; i <= fresh; i++)
        rm(i);
}

/* 실제 /proc: 메모리를 쥔 자식을 찾고, 끝나면 표에서 빠진다 */
static void test_real_proc(void)
{
    const size_t size = 64u << 20;
    struct tg_targets x;
    struct tg_targets y;
    int rfd = open("/proc", O_RDONLY | O_DIRECTORY);
    int ready[2];
    char c;
    pid_t p;

    TG_CHECK(pipe(ready) == 0);
    p = fork();
    if (p == 0) {
        char *m = malloc(size);

        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (m != NULL)
            memset(m, 1, size);
        if (write(ready[1], "x", 1) == 1)
            pause();
        _exit(m != NULL ? m[size / 2] : 1);
    }
    TG_CHECK(p > 0 && read(ready[0], &c, 1) == 1);
    tg_targets_init(&x);
    tg_targets_init(&y);
    x.min_bytes = size / 2;
    y.min_bytes = size / 2;
    TG_CHECK(tg_targets_rebuild(&x, NULL, rfd, 1) == 0);
    if (x.skipped == 0) {
        TG_CHECK(tg_targets_find(&x, (uint64_t)p) != NULL);
        TG_CHECK(tg_pidfd_signal(tg_targets_find(&x, (uint64_t)p)->pidfd, SIGKILL) == 0);
        TG_CHECK(fp_dead(p, 5000));
    }
    fp_reap(p);
    TG_CHECK(tg_targets_rebuild(&y, &x, rfd, 2) == 0);
    TG_CHECK(tg_targets_find(&y, (uint64_t)p) == NULL);
    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    close(rfd);
    close(ready[0]);
    close(ready[1]);
}

/* ---------- 스캔 스레드 ---------- */

static bool wait_for(struct tg_scanner *s, int i, bool present)
{
    for (int k = 0; k < 150; k++) {
        bool has = get(tg_scanner_acquire(s), i) != NULL;

        tg_scanner_release(s);
        if (has == present)
            return true;
        usleep(20000);
    }
    return false;
}

static bool wait_scans(struct tg_scanner *s, unsigned n)
{
    for (int i = 0; i < 150 && atomic_load(&s->scans) < n; i++)
        usleep(20000);
    return atomic_load(&s->scans) >= n;
}

static void test_scanner(void)
{
    static struct tg_scanner s;
    const struct tg_targets *t;

    mk(0, 1000);
    TG_CHECK(tg_scanner_start(&s, root, &FP_NO_EXTRA, 0, 20) == 0);
    TG_CHECK_EQ_U64(tg_scanner_acquire(&s)->n, 0); /* 켤 때는 스캔하지 않는다 */
    tg_scanner_release(&s);

    tg_scanner_watch(&s, true);
    TG_CHECK(wait_for(&s, 0, true));
    mk(1, 1000); /* 관찰 도중 나타난 것도 담는다 */
    TG_CHECK(wait_for(&s, 1, true));
    fp_status(root, kids[0], "app", -1); /* 끝난 것은 빠진다 */
    TG_CHECK(wait_for(&s, 0, false));

    /* 메인이 표를 잡고 있는 동안에는 그 표가 바뀌지 않는다 */
    t = tg_scanner_acquire(&s);
    TG_CHECK_EQ_U64(t->n, 1);
    mk(2, 1000);
    for (int i = 0; i < 15; i++) {
        usleep(20000);
        TG_CHECK_EQ_U64(t->n, 1);
    }
    tg_scanner_release(&s);
    TG_CHECK(wait_for(&s, 2, true));

    tg_scanner_stop(&s);
    tg_scanner_stop(&s); /* 두 번 불러도 안전 */
    for (int i = 0; i < 3; i++)
        rm(i);
}

static void test_scanner_sleeps_until_needed(void)
{
    static struct tg_scanner s;
    const struct tg_protect_extra extra = {"app.*", "mydb"};
    const struct tg_targets *t;
    uint64_t seen_ns;
    unsigned n;

    mk(0, 1000);
    mk(1, 1000);
    fp_cgroup(root, kids[1], "/user.slice/session-1.scope");
    fp_comm(root, kids[1], "mydb");
    TG_CHECK(tg_scanner_start(&s, root, &extra, 0, 20) == 0);
    usleep(200000);
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 0); /* 평소에는 스캔하지 않는다 */

    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 3)); /* 관찰 중에는 되풀이한다 */
    t = tg_scanner_acquire(&s);
    TG_CHECK(tg_scanner_checked(&s, t));
    TG_CHECK_EQ_U64(t->n, 2);
    TG_CHECK_EQ_U64(get(t, 0)->protect, TG_PROTECT_YES); /* 두 명단이 표까지 전달된다 */
    TG_CHECK_EQ_U64(get(t, 1)->protect, TG_PROTECT_YES);
    seen_ns = get(t, 0)->first_seen_ns;
    tg_scanner_release(&s);

    /* 관찰이 끝나면 멈추고, 표는 그대로 남는다 */
    tg_scanner_watch(&s, false);
    usleep(100000);
    n = atomic_load(&s.scans);
    fp_status(root, kids[1], "app", -1);
    usleep(200000);
    TG_CHECK_EQ_U64(atomic_load(&s.scans), n);
    TG_CHECK_EQ_U64(tg_scanner_acquire(&s)->n, 2);
    tg_scanner_release(&s);

    /* 다음 관찰에서도 발견 시각이 이어져 유예가 다시 시작되지 않는다. 끝난 것은 이때 정리한다 */
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_for(&s, 1, false));
    TG_CHECK_EQ_U64(get(tg_scanner_acquire(&s), 0)->first_seen_ns, seen_ns);
    tg_scanner_release(&s);
    TG_CHECK_EQ_U64(atomic_load(&s.scan_errors), 0);
    tg_scanner_stop(&s);
    rm(0);
    rm(1);
}

static void test_scanner_watch_is_immediate(void)
{
    static struct tg_scanner s;

    mk(0, 1000);
    TG_CHECK(tg_scanner_start(&s, root, &FP_NO_EXTRA, 0, 60000) == 0);
    /* 간격이 1분이어도 관찰 시작은 기다리지 않는다 */
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 1));
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 1);
    tg_scanner_watch(&s, false);
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 2));
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 2);
    tg_scanner_stop(&s);
    rm(0);
}

static uint64_t incomplete_since(struct tg_scanner *s)
{
    uint64_t v = tg_scanner_acquire(s)->incomplete_ns;

    tg_scanner_release(s);
    return v;
}

/* 열지 못하는 스캔이 이어지면 처음 시각을 유지해 기다림에 끝이 있고, 열리거나 새 관찰이면 새로 센다 */
static void test_scanner_incomplete_since(void)
{
    static struct tg_scanner s;
    struct tg_targets t;
    uint64_t first;

    mk(0, 1000);
    TG_CHECK(tg_scanner_start(&s, root, &FP_NO_EXTRA, 0, 10) == 0);
    fault_on(FAULT_OPENAT, -1, status_path(0), ENOMEM);
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 1));
    first = incomplete_since(&s);
    TG_CHECK(first != 0);
    TG_CHECK(wait_scans(&s, 4));
    TG_CHECK_EQ_U64(incomplete_since(&s), first);
    TG_CHECK(atomic_load(&s.open_errors) >= 4);

    tg_scanner_watch(&s, false);
    tg_scanner_watch(&s, true); /* 새 관찰 */
    for (int i = 0; i < 150 && incomplete_since(&s) == first; i++)
        usleep(20000);
    TG_CHECK(incomplete_since(&s) > first);

    fault_off();
    TG_CHECK(wait_for(&s, 0, true));
    TG_CHECK_EQ_U64(incomplete_since(&s), 0);
    tg_scanner_stop(&s);
    rm(0);

    tg_targets_init(&t);
    TG_CHECK(!tg_scanner_incomplete(&t, 100, 50));
    t.incomplete_ns = 100;
    TG_CHECK(tg_scanner_incomplete(&t, 90, 50)); /* 틱 시각을 잰 뒤에 스캔이 시작됐다 */
    TG_CHECK(tg_scanner_incomplete(&t, 149, 50));
    TG_CHECK(!tg_scanner_incomplete(&t, 150, 50));
}

static void test_scanner_start_failure(void)
{
    static struct tg_scanner s;
    struct rlimit old;
    struct rlimit low;
    int next = dup(0);

    TG_CHECK(tg_scanner_start(&s, "/nonexistent/tg", &FP_NO_EXTRA, 0, 20) == -ENOENT);
    tg_scanner_stop(&s);
    TG_CHECK(next >= 0);
    close(next);
    TG_CHECK(getrlimit(RLIMIT_NOFILE, &old) == 0);
    low = old;
    low.rlim_cur = (rlim_t)next + 1; /* /proc은 열리고 eventfd는 열리지 않는다 */
    TG_CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    TG_CHECK(tg_scanner_start(&s, root, &FP_NO_EXTRA, 0, 20) == -EMFILE);
    TG_CHECK(setrlimit(RLIMIT_NOFILE, &old) == 0);
    tg_scanner_stop(&s); /* 시작 실패 후 호출해도 안전 */
    TG_CHECK(!fd_open(next)); /* 열었던 것은 닫는다 */
}

int main(void)
{
    snprintf(root, sizeof(root), "/tmp/tg_targets_XXXXXX");
    if (mkdtemp(root) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    for (int i = 0; i < NKIDS; i++)
        kids[i] = fp_spawn();
    proc_fd = open(root, O_RDONLY | O_DIRECTORY);

    TG_RUN(test_rebuild_basic);
    TG_RUN(test_rebuild_reuse_and_remove);
    TG_RUN(test_rebuild_failure_keeps_cur);
    TG_RUN(test_reused_pid_is_new_entry);
    TG_RUN(test_read_failure_keeps_entry);
    TG_RUN(test_open_failure_is_counted);
    TG_RUN(test_dead_pid_is_not_added);
    TG_RUN(test_protect_is_refreshed);
    TG_RUN(test_size_filter);
    TG_RUN(test_overflow);
    TG_RUN(test_full_table_drops_small);
    TG_RUN(test_real_proc);
    TG_RUN(test_scanner);
    TG_RUN(test_scanner_sleeps_until_needed);
    TG_RUN(test_scanner_watch_is_immediate);
    TG_RUN(test_scanner_incomplete_since);
    TG_RUN(test_scanner_start_failure);

    for (int i = 0; i < NKIDS; i++)
        fp_reap(kids[i]);
    close(proc_fd);
    fp_run("rm -rf '%s'", root);
    return tg_test_finish();
}
