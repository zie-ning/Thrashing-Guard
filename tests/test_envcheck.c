/*
 * test_envcheck.c - 시작 시 환경 점검 단위 테스트
 */
#include <string.h>
#include <sys/statfs.h>

#include "envcheck.h"
#include "tg_test.h"

static void test_not_cgroup2(void)
{
    struct tg_env_report r;

    tg_env_check("/tmp", "/proc", &r);
    TG_CHECK(r.n >= 1 && strstr(r.issue[0], "cgroup v2 is not mounted") != NULL);
    tg_env_check("/nonexistent/tg", "/nonexistent/tg", &r);
    TG_CHECK_EQ_U64(r.n, 2);
    TG_CHECK(strstr(r.issue[1], "/proc/<pid>/cgroup") != NULL);
}

static void test_this_machine(void)
{
    struct tg_env_report r;
    struct statfs sf;

    if (statfs("/sys/fs/cgroup", &sf) != 0 || (unsigned long)sf.f_type != 0x63677270ul) {
        printf("건너뜀 test_this_machine: cgroup v2가 아니다\n");
        return;
    }
    tg_env_check("/sys/fs/cgroup", "/proc", &r);
    TG_CHECK_EQ_U64(r.n, 0);
}

int main(void)
{
    TG_RUN(test_not_cgroup2);
    TG_RUN(test_this_machine);
    return tg_test_finish();
}
