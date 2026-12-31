/*
 * test_procinfo.c - /proc/<pid> 읽기와 pidfd 단위 테스트
 */
#include <errno.h>

#include "fakeproc.h"
#include "procinfo.h"

static void test_parse_pid(void)
{
    static const char *const bad[] = {"", "0", "self", "12a", "-1", "4294967296", "99999999999", " 1", "1 "};
    uint64_t pid = 0;

    TG_CHECK(tg_parse_pid("1", &pid) && pid == 1);
    TG_CHECK(tg_parse_pid("4194304", &pid) && pid == 4194304);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        TG_CHECK(!tg_parse_pid(bad[i], &pid));
}

static bool anon(const char *s, uint64_t *kib)
{
    return tg_status_anon(s, strlen(s), kib);
}

static void test_status(void)
{
    uint64_t kib = 7;
    char c[16];
    const char *s = "Name:\tmy app\nRssAnon:\t   1234 kB\nRssFile:\t 9 kB\n";

    TG_CHECK(anon(s, &kib));
    TG_CHECK_EQ_U64(kib, 1234);
    TG_CHECK(anon("RssAnon:\t0 kB", &kib) && kib == 0);
    TG_CHECK(!anon("Name:\tkworker\nThreads:\t1\n", &kib));
    TG_CHECK(!anon("RssAnon:\t kB\n", &kib));
    TG_CHECK(!anon("RssAnon:\t99999999999999999999999 kB\n", &kib));
    TG_CHECK(!anon("", &kib));

    /* 로그의 칸을 나누는 문자를 이름에 넣을 수 없게 한다 */
    tg_status_comm(s, strlen(s), c, sizeof(c));
    TG_CHECK(strcmp(c, "my_app") == 0);
    s = "Name:\tx pid=1\\n=\n";
    tg_status_comm(s, strlen(s), c, sizeof(c));
    TG_CHECK(strcmp(c, "x_pid_1_n_") == 0);
    s = "Name:\taaaaaaaaaaaaaaaaaaaaaaaaa\n";
    tg_status_comm(s, strlen(s), c, sizeof(c));
    TG_CHECK(strlen(c) == 15);
    tg_status_comm("", 0, c, sizeof(c));
    TG_CHECK(strcmp(c, "-") == 0);
}

static void test_small_int(void)
{
    long v = 0;

    TG_CHECK(tg_parse_small_int("-1000\n", 6, &v) && v == -1000);
    TG_CHECK(tg_parse_small_int("0", 1, &v) && v == 0);
    TG_CHECK(!tg_parse_small_int("", 0, &v));
    TG_CHECK(!tg_parse_small_int("-", 1, &v));
    TG_CHECK(!tg_parse_small_int("1x", 2, &v));
    TG_CHECK(!tg_parse_small_int("9999999", 7, &v));
}

/* 실제 /proc에서: 자식이 끝나면 열어 둔 status도 pidfd도 끝났다고 알려 준다 */
static void test_real_process(void)
{
    char buf[TG_STATUS_BUF];
    uint64_t kib = 0;
    size_t len = 0;
    pid_t p = fp_spawn();
    int pfd = open("/proc", O_RDONLY | O_DIRECTORY);
    int st = tg_proc_open(pfd, (uint64_t)p, "status");
    int fd = tg_pidfd_open((uint64_t)p);

    TG_CHECK(st >= 0 && fd >= 0);
    TG_CHECK(tg_proc_read(pfd, (uint64_t)p, "status", buf, sizeof(buf), &len) == 0);
    TG_CHECK(tg_status_anon(buf, len, &kib) && kib > 0);
    TG_CHECK(tg_proc_read(pfd, (uint64_t)p, "status", buf, 16, &len) == -ENOBUFS);
    TG_CHECK(tg_pidfd_signal(fd, 0) == 0);
    TG_CHECK(tg_pidfd_signal(fd, SIGKILL) == 0);
    TG_CHECK(fp_dead(p, 5000));

    /* 좀비: 파일은 읽히지만 익명 메모리가 없다 */
    TG_CHECK(tg_proc_read(pfd, (uint64_t)p, "status", buf, sizeof(buf), &len) == 0);
    TG_CHECK(!tg_status_anon(buf, len, &kib));
    fp_reap(p);
    TG_CHECK(tg_pidfd_signal(fd, 0) == -ESRCH);
    TG_CHECK(tg_proc_gone(tg_proc_read(pfd, (uint64_t)p, "status", buf, sizeof(buf), &len)));
    TG_CHECK(pread(st, buf, sizeof(buf), 0) < 0 && tg_proc_gone(-errno));
    close(st);
    close(fd);
    close(pfd);
}

int main(void)
{
    TG_RUN(test_parse_pid);
    TG_RUN(test_status);
    TG_RUN(test_small_int);
    TG_RUN(test_real_process);
    return tg_test_finish();
}
