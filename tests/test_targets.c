/*
 * test_targets.c - 후보 cgroup 표와 스캔 스레드 단위 테스트
 *
 * 임시 디렉터리에 cgroup 구조를 흉내 낸다. 후보 조건은 "하위 디렉터리의 memory.current가 열린다"이다.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fault.h"
#include "protect.h"
#include "scanner.h"
#include "targets.h"
#include "tg_test.h"

static char root[64];

static void touch(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY, 0644);

    if (fd >= 0)
        close(fd);
}

static void mk_cg(const char *name, bool current)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%s", root, name);
    mkdir(p, 0755);
    if (current) {
        snprintf(p, sizeof(p), "%s/%s/memory.current", root, name);
        touch(p);
    }
}

static void rm_cg(const char *name)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%s/memory.current", root, name);
    unlink(p);
    snprintf(p, sizeof(p), "%s/%s", root, name);
    rmdir(p);
}

static void rm_file(const char *name)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%s", root, name);
    unlink(p);
}

static bool fd_open(int fd)
{
    return fd >= 0 && fcntl(fd, F_GETFD) != -1;
}

static void test_rebuild_basic(void)
{
    struct tg_targets x;
    const struct tg_target *a;

    mk_cg("a", true);
    mk_cg("b", true);
    mk_cg("c", false); /* memory.current 없음: 제외 */
    {
        char p[256];
        snprintf(p, sizeof(p), "%s/f", root);
        touch(p); /* 일반 파일: 제외 */
    }

    tg_targets_init(&x);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 777) == 0);
    TG_CHECK_EQ_U64(x.n, 2);
    TG_CHECK_EQ_U64(x.skipped, 0);
    TG_CHECK_EQ_U64(x.unopened, 0); /* 후보가 아닌 것(c, f)은 열지 못한 것으로 세지 않는다 */
    a = tg_targets_find(&x, "a");
    TG_CHECK(a != NULL);
    TG_CHECK(tg_targets_find(&x, "b") != NULL);
    TG_CHECK(tg_targets_find(&x, "c") == NULL);
    TG_CHECK(tg_targets_find(&x, "f") == NULL);
    if (a != NULL) {
        TG_CHECK(fd_open(a->current_fd));
        TG_CHECK_EQ_U64(a->first_seen_ns, 777); /* 처음 담은 것도 유예한다 */
    }

    tg_targets_release(&x, NULL);
    TG_CHECK_EQ_U64(x.n, 0);
    rm_cg("a");
    rm_cg("b");
    rm_cg("c");
    rm_file("f");
}

static void test_rebuild_reuse_and_remove(void)
{
    struct tg_targets x;
    struct tg_targets y;
    int a_fd;
    int b_fd;
    const struct tg_target *e;

    mk_cg("a", true);
    mk_cg("b", true);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 100) == 0);
    a_fd = tg_targets_find(&x, "a")->current_fd;
    b_fd = tg_targets_find(&x, "b")->current_fd;

    /* b가 사라지고 d가 생긴다 */
    rm_cg("b");
    mk_cg("d", true);
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 500) == 0);
    TG_CHECK_EQ_U64(y.n, 2);
    e = tg_targets_find(&y, "a");
    TG_CHECK(e != NULL && e->current_fd == a_fd); /* fd 공유 */
    TG_CHECK(e != NULL && e->first_seen_ns == 100); /* 처음 담은 시각 유지 */
    e = tg_targets_find(&y, "d");
    TG_CHECK(e != NULL && e->first_seen_ns == 500); /* 새 항목은 지금 시각 */
    TG_CHECK(tg_targets_find(&y, "b") == NULL);
    /* x가 아직 b를 들고 있으므로 fd는 열려 있어야 한다 */
    TG_CHECK(fd_open(b_fd));

    /* x를 다시 만들 때 y에 없는 b의 fd가 닫힌다 */
    TG_CHECK(tg_targets_rebuild(&x, &y, root, 900) == 0);
    TG_CHECK(!fd_open(b_fd));
    TG_CHECK_EQ_U64(x.n, 2);
    TG_CHECK(fd_open(tg_targets_find(&x, "a")->current_fd));
    TG_CHECK(tg_targets_find(&x, "a")->current_fd == a_fd);

    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    rm_cg("a");
    rm_cg("d");
}

static void test_rebuild_failure_keeps_cur(void)
{
    struct tg_targets x;
    struct tg_targets y;
    int a_fd;

    mk_cg("a", true);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    a_fd = tg_targets_find(&x, "a")->current_fd;

    TG_CHECK(tg_targets_rebuild(&y, &x, "/nonexistent/tg", 2) == -ENOENT);
    TG_CHECK_EQ_U64(y.n, 0);
    TG_CHECK(fd_open(a_fd)); /* 실패해도 현재 표는 그대로 */
    TG_CHECK_EQ_U64(x.n, 1);

    tg_targets_release(&x, NULL);
    rm_cg("a");
}

static void test_recreated_cgroup_is_new_entry(void)
{
    struct tg_targets x;
    struct tg_targets y;
    const struct tg_target *e;
    char p[256];
    char q[256];
    int old_fd;

    mk_cg("a", true);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    e = tg_targets_find(&x, "a");
    TG_CHECK(e != NULL);
    if (e == NULL) {
        tg_targets_release(&x, NULL);
        rm_cg("a");
        return;
    }
    TG_CHECK_EQ_U64(e->first_seen_ns, 1);
    old_fd = e->current_fd;

    /* 같은 이름으로 다시 만들어진 cgroup: memory.current가 다른 파일이 되었다 */
    snprintf(p, sizeof(p), "%s/a/memory.current.new", root);
    snprintf(q, sizeof(q), "%s/a/memory.current", root);
    touch(p);
    TG_CHECK(rename(p, q) == 0);

    TG_CHECK(tg_targets_rebuild(&y, &x, root, 5) == 0);
    e = tg_targets_find(&y, "a");
    TG_CHECK(e != NULL);
    if (e != NULL) {
        TG_CHECK(e->current_fd != old_fd); /* 옛 fd를 재사용하지 않는다 */
        TG_CHECK_EQ_U64(e->first_seen_ns, 5); /* 새로 발견한 것으로 다뤄 유예가 다시 시작된다 */
    }

    /* 옛 표를 버리면 옛 fd가 닫힌다 */
    tg_targets_release(&x, &y);
    TG_CHECK(!fd_open(old_fd));
    tg_targets_release(&y, NULL);
    rm_cg("a");
    snprintf(p, sizeof(p), "%s/a", root);
    rmdir(p);
}

/* 같은 cgroup인지 잠깐 확인하지 못한 것이면 유예를 다시 시작하지 않는다. 사라진 것이면 뺀다 */
static void test_identity_failure_keeps_entry(void)
{
    struct tg_targets x;
    struct tg_targets y;
    const struct tg_target *e;
    int fd;

    mk_cg("a", true);
    tg_targets_init(&x);
    tg_targets_init(&y);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 100) == 0);
    fd = tg_targets_find(&x, "a")->current_fd;

    fault_on(FAULT_FSTATAT, -1, "a/memory.current", ENOMEM);
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 500) == 0);
    fault_off();
    TG_CHECK_EQ_U64(y.n, 1);
    e = tg_targets_find(&y, "a");
    TG_CHECK(e != NULL && e->current_fd == fd);
    TG_CHECK(e != NULL && e->first_seen_ns == 100);

    rm_cg("a");
    TG_CHECK(tg_targets_rebuild(&x, &y, root, 900) == 0);
    TG_CHECK_EQ_U64(x.n, 0);
    tg_targets_release(&y, &x);
    tg_targets_release(&x, NULL);
}

/* 새 후보를 열지 못하면 세고, 다음 스캔에서 열리면 담는다 */
static void test_open_failure_is_counted(void)
{
    static const int errs[] = {ENOMEM, EMFILE, EIO, ENOENT, ENODEV};
    struct tg_targets x;
    struct tg_targets y;

    mk_cg("a", true);
    mk_cg("b", true);
    tg_targets_init(&x);
    tg_targets_init(&y);
    for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++) {
        fault_on(FAULT_OPENAT, -1, "a/memory.current", errs[i]);
        TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
        fault_off();
        TG_CHECK_EQ_U64(x.n, 1);
        TG_CHECK(tg_targets_find(&x, "b") != NULL);
        TG_CHECK_EQ_U64(x.unopened, i < 3 ? 1 : 0); /* 뒤의 둘은 사라진 것이다 */
        tg_targets_release(&x, NULL);
    }

    fault_on(FAULT_OPENAT, -1, "a/memory.current", ENOMEM);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    fault_off();
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 2) == 0);
    TG_CHECK_EQ_U64(y.n, 2);
    TG_CHECK_EQ_U64(y.unopened, 0);
    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    rm_cg("a");
    rm_cg("b");
}

static void test_match_filters_candidates(void)
{
    struct tg_targets x;

    mk_cg("docker-1.scope", true);
    mk_cg("docker-2.scope", true);
    mk_cg("sshd.service", true);
    mk_cg("myapp.service", true);

    /* 패턴이 없으면(NULL) 모두 후보 */
    tg_targets_init(&x);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    TG_CHECK_EQ_U64(x.n, 4);
    tg_targets_release(&x, NULL);

    /* 패턴에 맞는 것만 후보가 된다 */
    tg_targets_init(&x);
    x.match = "docker-*.scope, myapp.service";
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    TG_CHECK_EQ_U64(x.n, 3);
    TG_CHECK(tg_targets_find(&x, "docker-1.scope") != NULL);
    TG_CHECK(tg_targets_find(&x, "docker-2.scope") != NULL);
    TG_CHECK(tg_targets_find(&x, "myapp.service") != NULL);
    TG_CHECK(tg_targets_find(&x, "sshd.service") == NULL);
    tg_targets_release(&x, NULL);

    /* 맞는 이름이 없으면 후보 0개 */
    tg_targets_init(&x);
    x.match = "nomatch-*";
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    TG_CHECK_EQ_U64(x.n, 0);
    tg_targets_release(&x, NULL);

    rm_cg("docker-1.scope");
    rm_cg("docker-2.scope");
    rm_cg("sshd.service");
    rm_cg("myapp.service");
}

static void test_overflow(void)
{
    struct tg_targets x;
    char name[16];

    for (int i = 0; i < 34; i++) {
        snprintf(name, sizeof(name), "c%02d", i);
        mk_cg(name, true);
    }
    tg_targets_init(&x);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    TG_CHECK_EQ_U64(x.n, TG_MAX_TARGETS);
    TG_CHECK_EQ_U64(x.skipped, 2);

    /* 새 후보가 늘어도 기존 32개는 밀려나지 않는다 */
    {
        struct tg_targets y;
        char kept[TG_MAX_TARGETS][16];

        for (uint32_t i = 0; i < x.n; i++)
            snprintf(kept[i], sizeof(kept[i]), "%s", x.t[i].name);
        for (int i = 0; i < 3; i++) {
            snprintf(name, sizeof(name), "new%d", i);
            mk_cg(name, true);
        }
        tg_targets_init(&y);
        TG_CHECK(tg_targets_rebuild(&y, &x, root, 2) == 0);
        TG_CHECK_EQ_U64(y.n, TG_MAX_TARGETS);
        TG_CHECK_EQ_U64(y.skipped, 5);
        for (uint32_t i = 0; i < TG_MAX_TARGETS; i++)
            TG_CHECK(tg_targets_find(&y, kept[i]) != NULL);
        tg_targets_release(&y, &x);
        for (int i = 0; i < 3; i++) {
            snprintf(name, sizeof(name), "new%d", i);
            rm_cg(name);
        }
    }

    tg_targets_release(&x, NULL);
    for (int i = 0; i < 34; i++) {
        snprintf(name, sizeof(name), "c%02d", i);
        rm_cg(name);
    }
}

static void write_current(const char *name, unsigned long long bytes)
{
    char p[256];
    FILE *f;

    snprintf(p, sizeof(p), "%s/%s/memory.current", root, name);
    f = fopen(p, "w"); /* 같은 inode에 덮어쓴다 */
    if (f != NULL) {
        fprintf(f, "%llu\n", bytes);
        fclose(f);
    }
}

static void test_size_filter(void)
{
    struct tg_targets x;
    struct tg_targets y;

    mk_cg("big", true);
    mk_cg("small", true);
    write_current("big", 200);
    write_current("small", 99);
    tg_targets_init(&x);
    tg_targets_init(&y);
    x.min_bytes = 100;
    y.min_bytes = 100;
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 10) == 0);
    TG_CHECK_EQ_U64(x.n, 1);
    TG_CHECK(tg_targets_find(&x, "big") != NULL);

    /* 커지면 담고 그때부터 유예한다. 담은 것은 작아져도 남긴다 */
    write_current("small", 100);
    write_current("big", 1);
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 20) == 0);
    TG_CHECK_EQ_U64(y.n, 2);
    TG_CHECK(tg_targets_find(&y, "small") != NULL && tg_targets_find(&y, "small")->first_seen_ns == 20);
    TG_CHECK(tg_targets_find(&y, "big") != NULL && tg_targets_find(&y, "big")->first_seen_ns == 10);

    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    rm_cg("big");
    rm_cg("small");
}

static void test_full_table_drops_small(void)
{
    struct tg_targets x;
    struct tg_targets y;
    char name[16];
    int small_fd;

    for (int i = 0; i < TG_MAX_TARGETS; i++) {
        snprintf(name, sizeof(name), "c%02d", i);
        mk_cg(name, true);
        write_current(name, 100);
    }
    tg_targets_init(&x);
    tg_targets_init(&y);
    x.min_bytes = 100;
    y.min_bytes = 100;
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    TG_CHECK_EQ_U64(x.n, TG_MAX_TARGETS);
    small_fd = tg_targets_find(&x, "c07")->current_fd;

    /* 크기를 읽지 못한 새 후보는 담지 않고 센다 */
    mk_cg("new", true);
    write_current("new", 0);
    {
        char p[256];
        int fd;

        snprintf(p, sizeof(p), "%s/new/memory.current", root);
        fd = open(p, O_WRONLY | O_TRUNC); /* 빈 파일이라 숫자로 읽을 수 없다 */
        TG_CHECK(fd >= 0);
        close(fd);
    }
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 2) == 0);
    TG_CHECK(tg_targets_find(&y, "new") == NULL);
    TG_CHECK_EQ_U64(y.unopened, 1);

    /* 크기를 모르는 기존 후보는 원인일 수 있으므로 빼지 않는다 */
    write_current("new", 500);
    fault_on(FAULT_PREAD, small_fd, NULL, EIO);
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 2) == 0);
    fault_off();
    TG_CHECK(tg_targets_find(&y, "c07") != NULL);
    TG_CHECK_EQ_U64(y.skipped, 1);

    /* c07이 작아지고 새 큰 후보가 생기면 c07을 빼고 담는다 */
    write_current("c07", 10);
    TG_CHECK(tg_targets_rebuild(&y, &x, root, 2) == 0);
    TG_CHECK_EQ_U64(y.n, TG_MAX_TARGETS);
    TG_CHECK_EQ_U64(y.skipped, 0);
    TG_CHECK(tg_targets_find(&y, "new") != NULL);
    TG_CHECK(tg_targets_find(&y, "c07") == NULL);
    TG_CHECK(fd_open(small_fd)); /* 옛 표가 아직 들고 있다 */
    TG_CHECK(tg_targets_rebuild(&x, &y, root, 3) == 0);
    TG_CHECK_EQ_U64(x.n, TG_MAX_TARGETS);
    TG_CHECK(tg_targets_find(&x, "c07") == NULL);

    tg_targets_release(&x, &y);
    tg_targets_release(&y, NULL);
    rm_cg("new");
    for (int i = 0; i < TG_MAX_TARGETS; i++) {
        snprintf(name, sizeof(name), "c%02d", i);
        rm_cg(name);
    }
}

static void test_long_name(void)
{
    struct tg_targets x;
    char name[TG_TARGET_NAME_CAP + 8];
    char ok[TG_TARGET_NAME_CAP];

    /* Docker scope 이름 길이(약 80자)는 담긴다 */
    memset(ok, 'x', 80);
    ok[80] = '\0';
    mk_cg(ok, true);
    /* 용량을 넘는 이름은 조용히 제외된다 */
    memset(name, 'y', TG_TARGET_NAME_CAP + 4);
    name[TG_TARGET_NAME_CAP + 4] = '\0';
    mk_cg(name, true);

    tg_targets_init(&x);
    TG_CHECK(tg_targets_rebuild(&x, NULL, root, 1) == 0);
    TG_CHECK_EQ_U64(x.n, 1);
    TG_CHECK(tg_targets_find(&x, ok) != NULL);

    tg_targets_release(&x, NULL);
    rm_cg(ok);
    rm_cg(name);
}

static bool wait_for(struct tg_scanner *s, const char *name, bool present)
{
    for (int i = 0; i < 150; i++) {
        const struct tg_targets *t = tg_scanner_acquire(s);
        bool has = tg_targets_find(t, name) != NULL;

        tg_scanner_release(s);
        if (has == present)
            return true;
        usleep(20000);
    }
    return false;
}

static void touch_procs(const char *name, bool create)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%s/cgroup.procs", root, name);
    if (create)
        touch(p);
    else
        unlink(p);
}

static bool wait_scans(struct tg_scanner *s, unsigned n)
{
    for (int i = 0; i < 150 && atomic_load(&s->scans) < n; i++)
        usleep(20000);
    return atomic_load(&s->scans) >= n;
}

static void test_scanner(void)
{
    struct tg_scanner s;
    const struct tg_targets *t;

    mk_cg("a", true);
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 20) == 0);
    t = tg_scanner_acquire(&s);
    TG_CHECK_EQ_U64(t->n, 0); /* 켤 때는 스캔하지 않는다 */
    tg_scanner_release(&s);

    tg_scanner_watch(&s, true);
    TG_CHECK(wait_for(&s, "a", true));

    /* 관찰 도중 나타난 항목이 공개 표에 반영된다 */
    mk_cg("e", true);
    TG_CHECK(wait_for(&s, "e", true));
    t = tg_scanner_acquire(&s);
    TG_CHECK(tg_targets_find(t, "e") != NULL && tg_targets_find(t, "e")->first_seen_ns > 0);
    tg_scanner_release(&s);

    /* 사라진 항목은 표에서 빠진다 */
    rm_cg("a");
    TG_CHECK(wait_for(&s, "a", false));

    tg_scanner_stop(&s);
    tg_scanner_stop(&s); /* 두 번 불러도 안전 */
    rm_cg("e");
}

static void test_scanner_holds_table(void)
{
    struct tg_scanner s;
    const struct tg_targets *t;

    mk_cg("a", true);
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 20) == 0);
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_for(&s, "a", true));

    /* 메인이 표를 잡고 있는 동안에는 그 표가 바뀌지 않는다 */
    t = tg_scanner_acquire(&s);
    TG_CHECK_EQ_U64(t->n, 1);
    mk_cg("g", true);
    for (int i = 0; i < 15; i++) {
        usleep(20000);
        TG_CHECK_EQ_U64(t->n, 1); /* 잡은 표는 그대로 */
    }
    tg_scanner_release(&s);
    /* 놓으면 갱신이 진행된다 */
    TG_CHECK(wait_for(&s, "g", true));

    tg_scanner_stop(&s);
    rm_cg("a");
    rm_cg("g");
}

static void test_scanner_sleeps_until_needed(void)
{
    struct tg_scanner s;
    const struct tg_targets *t;
    uint64_t seen_ns;
    unsigned n;

    mk_cg("a", true);
    touch_procs("a", true);
    mk_cg("b", true); /* cgroup.procs가 없어 보호 여부를 확인하지 못한다 */
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 20) == 0);

    /* 평소에는 주기가 여러 번 지나도, cgroup이 생겨도 스캔하지 않는다 */
    mk_cg("e", true);
    touch_procs("e", true);
    usleep(200000);
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 0);

    /* 관찰이 시작되면 스캔하고, 관찰 중에는 주기적으로 되풀이한다 */
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 3));
    t = tg_scanner_acquire(&s);
    TG_CHECK(tg_scanner_checked(&s, t));
    TG_CHECK_EQ_U64(t->n, 3);
    TG_CHECK(tg_targets_find(t, "a")->protect == TG_PROTECT_NO);
    TG_CHECK(tg_targets_find(t, "e")->protect == TG_PROTECT_NO);
    TG_CHECK(tg_targets_find(t, "b")->protect == TG_PROTECT_UNKNOWN);
    seen_ns = tg_targets_find(t, "a")->first_seen_ns;
    tg_scanner_release(&s);

    /* 확인하지 못한 후보만 다음 스캔에서 다시 확인한다. 이미 확인한 a는 다시 보지 않는다 */
    touch_procs("a", false);
    touch_procs("b", true);
    n = atomic_load(&s.scans);
    TG_CHECK(wait_scans(&s, n + 2));
    t = tg_scanner_acquire(&s);
    TG_CHECK(tg_targets_find(t, "a")->protect == TG_PROTECT_NO);
    TG_CHECK(tg_targets_find(t, "b")->protect == TG_PROTECT_NO);
    tg_scanner_release(&s);

    /* 관찰이 끝나면 멈추고, 표는 그대로 남는다 */
    tg_scanner_watch(&s, false);
    usleep(100000);
    n = atomic_load(&s.scans);
    touch_procs("e", false);
    rm_cg("e");
    usleep(200000);
    TG_CHECK_EQ_U64(atomic_load(&s.scans), n);
    t = tg_scanner_acquire(&s);
    TG_CHECK_EQ_U64(t->n, 3);
    tg_scanner_release(&s);

    /* 다음 관찰에서도 발견 시각이 이어져 유예가 다시 시작되지 않는다. 사라진 것은 이때 정리한다 */
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_for(&s, "e", false));
    t = tg_scanner_acquire(&s);
    TG_CHECK_EQ_U64(tg_targets_find(t, "a")->first_seen_ns, seen_ns);
    tg_scanner_release(&s);
    TG_CHECK_EQ_U64(atomic_load(&s.scan_errors), 0);

    tg_scanner_stop(&s);
    touch_procs("b", false);
    rm_cg("a");
    rm_cg("b");
}

static void test_scanner_watch_is_immediate(void)
{
    struct tg_scanner s;

    mk_cg("a", true);
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 60000) == 0);
    /* 간격이 1분이어도 관찰 시작은 기다리지 않는다 */
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 1));
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 1);

    /* 짧은 관찰이 끝난 뒤 곧바로 다시 시작해도 마찬가지다 */
    tg_scanner_watch(&s, false);
    tg_scanner_watch(&s, true);
    TG_CHECK(wait_scans(&s, 2));
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 2);

    tg_scanner_stop(&s);
    rm_cg("a");
}

static void test_scanner_parent_recreated(void)
{
    struct tg_scanner s;

    TG_CHECK(rmdir(root) == 0);
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 20) == 0);
    tg_scanner_watch(&s, true);
    for (int i = 0; i < 150 && atomic_load(&s.scan_errors) < 2; i++)
        usleep(20000);
    TG_CHECK(atomic_load(&s.scan_errors) >= 2); /* 관찰 중에는 실패해도 다시 시도한다 */
    TG_CHECK_EQ_U64(atomic_load(&s.scans), 0);

    TG_CHECK(mkdir(root, 0755) == 0);
    mk_cg("a", true);
    TG_CHECK(wait_for(&s, "a", true));

    tg_scanner_stop(&s);
    rm_cg("a");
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
    uint64_t second;

    mk_cg("a", true);
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 10) == 0);
    fault_on(FAULT_OPENAT, -1, "a/memory.current", ENOMEM);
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
    second = incomplete_since(&s);
    TG_CHECK(second > first);

    fault_off();
    TG_CHECK(wait_for(&s, "a", true));
    TG_CHECK_EQ_U64(incomplete_since(&s), 0);
    tg_scanner_stop(&s);
    rm_cg("a");

    tg_targets_init(&t);
    TG_CHECK(!tg_scanner_incomplete(&t, 100, 50));
    t.incomplete_ns = 100;
    TG_CHECK(tg_scanner_incomplete(&t, 90, 50)); /* 틱 시각을 잰 뒤에 스캔이 시작됐다 */
    TG_CHECK(tg_scanner_incomplete(&t, 149, 50));
    TG_CHECK(!tg_scanner_incomplete(&t, 150, 50));
}

static void test_scanner_start_failure(void)
{
    struct tg_scanner s;
    struct rlimit old;
    struct rlimit low;
    int next = dup(0);

    TG_CHECK(next >= 0);
    close(next);
    TG_CHECK(getrlimit(RLIMIT_NOFILE, &old) == 0);
    low = old;
    low.rlim_cur = (rlim_t)next + 1; /* /proc은 열리고 eventfd는 열리지 않는다 */
    TG_CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    TG_CHECK(tg_scanner_start(&s, root, NULL, 0, 20) == -EMFILE);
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

    TG_RUN(test_rebuild_basic);
    TG_RUN(test_rebuild_reuse_and_remove);
    TG_RUN(test_rebuild_failure_keeps_cur);
    TG_RUN(test_recreated_cgroup_is_new_entry);
    TG_RUN(test_identity_failure_keeps_entry);
    TG_RUN(test_open_failure_is_counted);
    TG_RUN(test_match_filters_candidates);
    TG_RUN(test_overflow);
    TG_RUN(test_size_filter);
    TG_RUN(test_full_table_drops_small);
    TG_RUN(test_long_name);
    TG_RUN(test_scanner);
    TG_RUN(test_scanner_holds_table);
    TG_RUN(test_scanner_sleeps_until_needed);
    TG_RUN(test_scanner_watch_is_immediate);
    TG_RUN(test_scanner_parent_recreated);
    TG_RUN(test_scanner_incomplete_since);
    TG_RUN(test_scanner_start_failure);

    rmdir(root);
    return tg_test_finish();
}
