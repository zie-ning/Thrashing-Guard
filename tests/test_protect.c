/*
 * test_protect.c - 보호 대상 판정 단위 테스트
 *
 * 임시 폴더에 가짜 /proc과 가짜 cgroup 트리(cgroup.procs)를 만든다. 자식 프로세스는 필요 없다.
 */
#include "fakeproc.h"
#include "fault.h"
#include "protect.h"

static char root[64];
static char proc_dir[96];
static char cg_dir[96];
static int proc_fd;

static bool path(const char *p, const char *extra, const char *want_unit)
{
    char unit[TG_UNIT_CAP];
    bool r = tg_protect_path(p, strlen(p), extra, unit, sizeof(unit));

    if (strcmp(unit, want_unit) != 0)
        fprintf(stderr, "  %s: unit=%s, 기대값 %s\n", p, unit, want_unit);
    TG_CHECK(strcmp(unit, want_unit) == 0);
    return r;
}

static void test_builtin_list(void)
{
    TG_CHECK(path("/system.slice/systemd-logind.service", "", "systemd-logind.service"));
    TG_CHECK(path("/system.slice/systemd-udevd.service/udev", "", "systemd-udevd.service"));
    TG_CHECK(path("/system.slice/dbus.service", "", "dbus.service"));
    TG_CHECK(path("/system.slice/dbus-broker.service", "", "dbus-broker.service"));
    TG_CHECK(path("/system.slice/ssh.service", "", "ssh.service"));
    TG_CHECK(path("/system.slice/sshd.service", "", "sshd.service"));
    TG_CHECK(path("/system.slice/system-x.slice/systemd-fsck@sda.service", "", "systemd-fsck@sda.service"));
    TG_CHECK(!path("/user.slice/user-1000.slice/user@1000.service/init.scope", "", "user@1000.service"));

    TG_CHECK(!path("/system.slice/cron.service", "", "cron.service"));
    TG_CHECK(!path("/system.slice/nginx.service", "", "nginx.service"));
    TG_CHECK(!path("/init.scope", "", "init.scope"));
    TG_CHECK(!path("/user.slice/user-1000.slice/session-1.scope", "", "session-1.scope"));
    TG_CHECK(!path("/", "", "-"));
    TG_CHECK(!path("/system.slice", "", "-"));
    TG_CHECK(!path("/user.slice/user-1000.slice/user@1000.service", "", "user@1000.service"));
}

/* 컨테이너나 일반 사용자가 같은 이름의 cgroup을 만들어도 보호받지 못한다 */
static void test_spoofed_names(void)
{
    TG_CHECK(!path("/system.slice/docker-1a2b.scope/system.slice/ssh.service", "", "docker-1a2b.scope"));
    TG_CHECK(!path("/docker/1a2b/system.slice/ssh.service", "", "docker"));
    TG_CHECK(!path("/user.slice/user-1000.slice/user@1000.service/app.slice/dbus.service", "", "user@1000.service"));
    TG_CHECK(!path("/user.slice/user-1000.slice/user@1000.service/app.slice/init.scope", "", "user@1000.service"));
    TG_CHECK(!path("/user.slice/ssh.service", "", "ssh.service"));
    TG_CHECK(!path("/machine.slice/systemd-nspawn@box.service/payload/x", "", "systemd-nspawn@box.service"));
    TG_CHECK(!path("/ssh.service", "", "ssh.service"));
    TG_CHECK(!path("/system.slice/ssh.service.evil", "", "ssh.service.evil"));
}

static void test_extra_list(void)
{
    const char *extra = "redis-server.service, postgresql@*.service,docker-1a2b.scope";

    TG_CHECK(path("/system.slice/redis-server.service", extra, "redis-server.service"));
    TG_CHECK(path("/system.slice/system-postgresql.slice/postgresql@14-main.service", extra, "postgresql@14-main.service"));
    TG_CHECK(path("/system.slice/docker-1a2b.scope/x", extra, "docker-1a2b.scope"));
    TG_CHECK(!path("/system.slice/nginx.service", extra, "nginx.service"));
    TG_CHECK(!path("/system.slice/docker-ffff.scope/redis-server.service", extra, "docker-ffff.scope"));
    TG_CHECK(path("/system.slice/ssh.service", extra, "ssh.service")); /* 기본 명단은 그대로다 */
}

static void test_odd_paths(void)
{
    char p[600];
    char unit[TG_UNIT_CAP];

    /* 로그의 칸을 나누는 문자는 바꾼다 */
    TG_CHECK(!path("/a b\tc", "", "a_b_c"));
    /* 요소가 너무 길면 이름을 알 수 없다 */
    memset(p, 'x', sizeof(p));
    p[0] = '/';
    TG_CHECK(!tg_protect_path(p, sizeof(p), "*", unit, sizeof(unit)));
    TG_CHECK(strcmp(unit, "-") == 0);
    /* 로그용 이름만 잘린다. 비교는 전체로 한다 */
    p[200] = '\0';
    TG_CHECK(!tg_protect_path(p, 200, "xxx", unit, sizeof(unit)));
    TG_CHECK(strlen(unit) == TG_UNIT_CAP - 1);
}

static void test_cgroup_file(void)
{
    const char *path_out = NULL;
    size_t n = 0;
    const char *s = "12:memory:/x\n1:name=systemd:/y\n0::/system.slice/a.service\n";

    TG_CHECK(tg_cgroup_path(s, strlen(s), &path_out, &n));
    TG_CHECK(n == strlen("/system.slice/a.service") && memcmp(path_out, "/system.slice/a.service", n) == 0);
    s = "12:memory:/x\n";
    TG_CHECK(!tg_cgroup_path(s, strlen(s), &path_out, &n));
    TG_CHECK(!tg_cgroup_path("0::", 3, &path_out, &n));
}

static uint64_t proc(uint64_t pid, const char *match)
{
    const struct tg_protect_extra extra = {match, ""};

    return tg_protect_process(proc_fd, pid, &extra, NULL, 0);
}

static uint64_t named(uint64_t pid, const char *names)
{
    const struct tg_protect_extra extra = {"", names};

    return tg_protect_process(proc_fd, pid, &extra, NULL, 0);
}

static void test_process(void)
{
    char unit[TG_UNIT_CAP];

    fp_proc(proc_dir, 100, "a", 1, "/system.slice/app.service", 0);
    fp_proc(proc_dir, 101, "b", 1, "/system.slice/app.service", -1000);
    fp_proc(proc_dir, 102, "c", 1, "/system.slice/app.service", -999);
    fp_proc(proc_dir, 103, "d", 1, "/system.slice/ssh.service", 0);

    TG_CHECK_EQ_U64(proc(100, ""), TG_PROTECT_NO);
    TG_CHECK_EQ_U64(proc(100, "app.*"), TG_PROTECT_YES);
    TG_CHECK_EQ_U64(proc(101, ""), TG_PROTECT_YES);
    TG_CHECK_EQ_U64(proc(102, ""), TG_PROTECT_NO);
    TG_CHECK_EQ_U64(proc(103, ""), TG_PROTECT_YES);
    TG_CHECK_EQ_U64(proc(1, ""), TG_PROTECT_YES);                  /* 파일을 읽지 않아도 안다 */
    TG_CHECK_EQ_U64(proc((uint64_t)getpid(), ""), TG_PROTECT_YES); /* 데몬 자신 */
    TG_CHECK_EQ_U64(proc(999001, ""), TG_PROTECT_GONE);
    TG_CHECK_EQ_U64(tg_protect_process(proc_fd, 100, &FP_NO_EXTRA, unit, sizeof(unit)), TG_PROTECT_NO);
    TG_CHECK(strcmp(unit, "app.service") == 0);
}

static void test_process_name(void)
{
    const char *scope = "/user.slice/user-1000.slice/session-1.scope";

    fp_proc(proc_dir, 120, "myserver", 1, scope, 0);
    fp_proc(proc_dir, 121, "my app", 1, scope, 0);
    fp_proc(proc_dir, 122, "myserver", 1, "/system.slice/docker-1a2b.scope", 0);

    TG_CHECK_EQ_U64(named(120, "myserver"), TG_PROTECT_YES);
    TG_CHECK_EQ_U64(named(120, "db, my*"), TG_PROTECT_YES);
    TG_CHECK_EQ_U64(named(120, "server"), TG_PROTECT_NO); /* 전체가 맞아야 한다 */
    TG_CHECK_EQ_U64(named(120, "MyServer"), TG_PROTECT_NO);
    TG_CHECK_EQ_U64(named(120, ""), TG_PROTECT_NO);
    TG_CHECK_EQ_U64(named(121, "my app"), TG_PROTECT_YES);
    TG_CHECK_EQ_U64(named(121, "my_app"), TG_PROTECT_NO); /* 로그용으로 바꾼 이름과 비교하지 않는다 */
    TG_CHECK_EQ_U64(named(122, "myserver"), TG_PROTECT_YES); /* 컨테이너 안도 이름으로 보호한다 */
    TG_CHECK_EQ_U64(proc(120, "myserver"), TG_PROTECT_NO);   /* 두 명단은 서로 섞이지 않는다 */
    TG_CHECK_EQ_U64(named(120, "session-1.scope"), TG_PROTECT_NO);

    fault_on(FAULT_OPENAT, -1, "120/comm", ENOMEM);
    TG_CHECK_EQ_U64(named(120, "myserver"), TG_PROTECT_UNKNOWN);
    TG_CHECK_EQ_U64(named(120, ""), TG_PROTECT_NO); /* 명단이 없으면 이름을 읽지 않는다 */
    fault_off();
    fp_file(proc_dir, 120, "comm", "myserver"); /* 끝까지 읽었는지 알 수 없다 */
    TG_CHECK_EQ_U64(named(120, "myserver"), TG_PROTECT_UNKNOWN);
    fp_file(proc_dir, 120, "comm", "");
    TG_CHECK_EQ_U64(named(120, "myserver"), TG_PROTECT_UNKNOWN);
}

static void test_process_unreadable(void)
{
    fp_proc(proc_dir, 110, "x", 1, "/system.slice/app.service", 0);
    fault_on(FAULT_OPENAT, -1, "110/cgroup", ENOMEM);
    TG_CHECK_EQ_U64(proc(110, ""), TG_PROTECT_UNKNOWN);
    fault_on(FAULT_OPENAT, -1, "110/oom_score_adj", ENOMEM);
    TG_CHECK_EQ_U64(proc(110, ""), TG_PROTECT_UNKNOWN);
    fault_off();
    fp_file(proc_dir, 110, "oom_score_adj", "garbage\n");
    TG_CHECK_EQ_U64(proc(110, ""), TG_PROTECT_UNKNOWN);
    fp_file(proc_dir, 110, "cgroup", "1:memory:/x\n"); /* cgroup v2 소속이 없다 */
    TG_CHECK_EQ_U64(proc(110, ""), TG_PROTECT_UNKNOWN);
}

/* ---------- 묶음 확인. want는 100번이다 ---------- */

static uint64_t group_by(const char *rel, const char *names, uint64_t deadline)
{
    const struct tg_protect_extra extra = {"", names};
    char p[256];
    uint64_t r;
    int fd;

    snprintf(p, sizeof(p), "%s/%s", cg_dir, rel);
    fd = open(p, O_RDONLY | O_DIRECTORY);
    TG_CHECK(fd >= 0);
    r = tg_protect_cgroup(proc_fd, fd, 100, &extra, deadline);
    close(fd);
    return r;
}

static uint64_t group(const char *rel)
{
    return group_by(rel, "", UINT64_MAX);
}

static void test_group(void)
{
    fp_cg(cg_dir, "plain", "100\n102\n");
    TG_CHECK_EQ_U64(group("plain"), TG_PROTECT_NO);
    TG_CHECK_EQ_U64(group_by("plain", "c", UINT64_MAX), TG_PROTECT_YES); /* 102번의 이름 */
    fp_cg(cg_dir, "adj", "100\n101"); /* 마지막 줄에 개행이 없다 */
    TG_CHECK_EQ_U64(group("adj"), TG_PROTECT_YES);
    fp_cg(cg_dir, "exited", "999001\n100\n");
    TG_CHECK_EQ_U64(group("exited"), TG_PROTECT_NO);
    fp_cg(cg_dir, "other", "102\n"); /* 종료하려는 프로세스가 여기 없다 */
    TG_CHECK_EQ_U64(group("other"), TG_PROTECT_UNKNOWN);
    fp_cg(cg_dir, "garbage", "100\nabc\n");
    TG_CHECK_EQ_U64(group("garbage"), TG_PROTECT_UNKNOWN);
    fp_cg(cg_dir, "noprocs", NULL);
    TG_CHECK_EQ_U64(group("noprocs"), TG_PROTECT_UNKNOWN);

    fp_cg(cg_dir, "pod", "");
    fp_cg(cg_dir, "pod/app", "100\n");
    fp_cg(cg_dir, "pod/side", "");
    fp_cg(cg_dir, "pod/side/helper", "102\n");
    TG_CHECK_EQ_U64(group("pod"), TG_PROTECT_NO);
    fp_cg(cg_dir, "pod/side/helper", "103\n");
    TG_CHECK_EQ_U64(group("pod"), TG_PROTECT_YES);

    TG_CHECK_EQ_U64(group_by("plain", "", 1), TG_PROTECT_UNKNOWN); /* 이미 지난 기한 */
}

static void test_group_depth(void)
{
    char rel[256];
    int pos = snprintf(rel, sizeof(rel), "deep");

    fp_cg(cg_dir, rel, "100\n");
    for (int d = 1; d <= TG_PROTECT_MAX_DEPTH; d++) {
        pos += snprintf(rel + pos, sizeof(rel) - (size_t)pos, "/l%d", d);
        fp_cg(cg_dir, rel, "");
    }
    TG_CHECK_EQ_U64(group("deep"), TG_PROTECT_NO);
    snprintf(rel + pos, sizeof(rel) - (size_t)pos, "/more");
    fp_cg(cg_dir, rel, "");
    TG_CHECK_EQ_U64(group("deep"), TG_PROTECT_UNKNOWN); /* 상한 아래에 더 있다 */
}

static void test_group_many_pids(void)
{
    static char text[1 << 14];
    size_t len = (size_t)snprintf(text, sizeof(text), "100\n");

    /* 읽기 조각(1 KiB)을 여러 번 넘는 목록 */
    for (int pid = 500000; pid < 500400; pid++)
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%d\n", pid);
    fp_cg(cg_dir, "many", text);
    TG_CHECK_EQ_U64(group("many"), TG_PROTECT_NO);
    snprintf(text + len, sizeof(text) - len, "101\n");
    fp_cg(cg_dir, "many", text);
    TG_CHECK_EQ_U64(group("many"), TG_PROTECT_YES);
}

int main(void)
{
    snprintf(root, sizeof(root), "/tmp/tg_protect_XXXXXX");
    if (mkdtemp(root) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(proc_dir, sizeof(proc_dir), "%s/proc", root);
    snprintf(cg_dir, sizeof(cg_dir), "%s/cg", root);
    TG_CHECK(mkdir(proc_dir, 0700) == 0);
    TG_CHECK(mkdir(cg_dir, 0700) == 0);
    proc_fd = open(proc_dir, O_RDONLY | O_DIRECTORY);

    TG_RUN(test_builtin_list);
    TG_RUN(test_spoofed_names);
    TG_RUN(test_extra_list);
    TG_RUN(test_odd_paths);
    TG_RUN(test_cgroup_file);
    TG_RUN(test_process);
    TG_RUN(test_process_name);
    TG_RUN(test_process_unreadable);
    TG_RUN(test_group);
    TG_RUN(test_group_depth);
    TG_RUN(test_group_many_pids);

    close(proc_fd);
    fp_run("rm -rf '%s'", root);
    return tg_test_finish();
}
