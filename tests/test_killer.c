/*
 * test_killer.c - memory.oom.group 묶음 찾기와 종료 단위 테스트
 *
 * 실제로 프로세스가 죽는지는 VM에서 확인한다. 여기서는 고른 폴더와 cgroup.kill에 쓰인 내용만 본다.
 */
#include <errno.h>

#include "fakeproc.h"
#include "killer.h"

static char root[64];
static char proc_dir[96];
static char cg_dir[96];

static void put(const char *rel, const char *file, const char *text)
{
    char p[512];

    snprintf(p, sizeof(p), "%s/%s/%s", cg_dir, rel, file);
    fp_write(p, text);
}

/* 찾은 폴더가 want인지 확인한다. want가 NULL이면 rc를 돌려주기만 한다 */
static int find(const char *want)
{
    int pfd = open(proc_dir, O_RDONLY | O_DIRECTORY);
    int cfd = open(cg_dir, O_RDONLY | O_DIRECTORY);
    int fd = tg_oom_group_open(pfd, 100, cfd);

    if (fd >= 0) {
        struct stat a;
        struct stat b;
        char p[512];

        TG_CHECK(want != NULL);
        snprintf(p, sizeof(p), "%s/%s", cg_dir, want != NULL ? want : "");
        TG_CHECK(fstat(fd, &a) == 0 && stat(p, &b) == 0 && a.st_ino == b.st_ino);
        close(fd);
        fd = 0;
    }
    close(pfd);
    close(cfd);
    return fd;
}

static void test_find_group(void)
{
    fp_cg(cg_dir, "s.slice/app.service/w", "");
    fp_proc(proc_dir, 100, "a", 1, "/s.slice/app.service/w", 0);

    TG_CHECK(find(NULL) == -ENOENT); /* 파일이 없다 */
    put("s.slice", "memory.oom.group", "0\n");
    put("s.slice/app.service/w", "memory.oom.group", "1\n");
    TG_CHECK(find("s.slice/app.service/w") == 0);
    put("s.slice/app.service", "memory.oom.group", "1\n");
    TG_CHECK(find("s.slice/app.service") == 0); /* 여러 단계면 가장 위의 것 */

    put("s.slice", "memory.oom.group", "x\n");
    TG_CHECK(find(NULL) == -EINVAL); /* 읽지 못하면 묶음이 아니라고 단정하지 않는다 */
    put("s.slice", "memory.oom.group", "0\n");

    fp_cgroup(proc_dir, 100, "/s.slice/none.service");
    TG_CHECK(find(NULL) == -ENOENT);
    fp_cgroup(proc_dir, 100, "/../x");
    TG_CHECK(find(NULL) == -EINVAL);
    fp_cgroup(proc_dir, 100, "/");
    TG_CHECK(find(NULL) == -ENOENT);
    fp_file(proc_dir, 100, "cgroup", "1:memory:/\n");
    TG_CHECK(find(NULL) == -EINVAL);
}

static void test_kill(void)
{
    char p[512];
    char v[8] = "";
    int fd;
    int k;

    fp_cg(cg_dir, "k", "");
    snprintf(p, sizeof(p), "%s/k", cg_dir);
    fd = open(p, O_RDONLY | O_DIRECTORY);
    TG_CHECK(tg_kill_cgroup(fd) == -ENOTSUP); /* 리눅스 5.14 미만 */
    put("k", "cgroup.kill", "");
    TG_CHECK(tg_kill_cgroup(fd) == 0);
    snprintf(p, sizeof(p), "%s/k/cgroup.kill", cg_dir);
    k = open(p, O_RDONLY);
    TG_CHECK(read(k, v, sizeof(v) - 1) == 1 && v[0] == '1');
    close(k);
    close(fd);
    TG_CHECK(tg_kill_cgroup(-1) == -EBADF);
}

int main(void)
{
    snprintf(root, sizeof(root), "/tmp/tg_killer_XXXXXX");
    if (mkdtemp(root) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(proc_dir, sizeof(proc_dir), "%s/proc", root);
    snprintf(cg_dir, sizeof(cg_dir), "%s/cg", root);
    TG_CHECK(mkdir(proc_dir, 0700) == 0);
    TG_CHECK(mkdir(cg_dir, 0700) == 0);

    TG_RUN(test_find_group);
    TG_RUN(test_kill);

    fp_run("rm -rf '%s'", root);
    return tg_test_finish();
}
