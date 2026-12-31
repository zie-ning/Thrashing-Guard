/*
 * fakeproc.h - 가짜 /proc과 잠든 자식 프로세스
 *
 * pidfd는 실제 프로세스에만 열리므로 자식을 띄우고, 그 PID 이름으로 임시 폴더에 가짜 /proc/<pid>를 만들어
 * 메모리, 소속, oom_score_adj를 마음대로 정한다. 테스트 프로그램에만 들어간다.
 */
#ifndef TG_FAKEPROC_H
#define TG_FAKEPROC_H

#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "protect.h"
#include "tg_test.h"

/* 설정으로 더한 보호 명단이 없다 */
static const struct tg_protect_extra FP_NO_EXTRA __attribute__((unused)) = {"", ""};

static inline void fp_write(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    TG_CHECK(fd >= 0);
    if (fd >= 0) {
        TG_CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
        close(fd);
    }
}

#define fp_run(...)                                                                                                    \
    do {                                                                                                               \
        char cmd_[512];                                                                                                \
                                                                                                                       \
        snprintf(cmd_, sizeof(cmd_), __VA_ARGS__);                                                                     \
        TG_CHECK(system(cmd_) == 0);                                                                                   \
    } while (0)

/* 신호가 올 때까지 잠든 자식. 테스트가 죽으면 함께 끝난다 */
static inline pid_t fp_spawn(void)
{
    pid_t p = fork();

    if (p == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        for (;;)
            pause();
    }
    if (p < 0) {
        /* -1을 그대로 쓰면 kill(-1)이 다른 프로세스까지 죽인다 */
        perror("fork");
        exit(1);
    }
    return p;
}

static inline void fp_reap(pid_t p)
{
    if (p > 0) {
        kill(p, SIGKILL);
        waitpid(p, NULL, 0);
    }
}

/* 끝났으면 true. 최대 wait_ms를 기다린다. 거두지는 않으므로 여러 번 불러도 된다 */
static inline bool fp_dead(pid_t p, int wait_ms)
{
    for (int i = 0;; i += 10) {
        siginfo_t si;

        memset(&si, 0, sizeof(si));
        if (waitid(P_PID, (id_t)p, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == p)
            return true;
        if (i >= wait_ms)
            return false;
        usleep(10000);
    }
}

static inline void fp_file(const char *dir, long pid, const char *file, const char *text)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%ld/%s", dir, pid, file);
    fp_write(p, text);
}

/* anon_kib < 0이면 RssAnon 줄이 없다(커널 스레드, 좀비). 같은 파일에 덮어쓰므로 열어 둔 fd에도 보인다 */
static inline void fp_status(const char *dir, long pid, const char *comm, long anon_kib)
{
    char v[256];

    if (anon_kib >= 0)
        snprintf(v, sizeof(v), "Name:\t%s\nPid:\t%ld\nVmRSS:\t%ld kB\nRssAnon:\t%8ld kB\nThreads:\t1\n", comm, pid,
                 anon_kib + 100, anon_kib);
    else
        snprintf(v, sizeof(v), "Name:\t%s\nState:\tZ (zombie)\nPid:\t%ld\nThreads:\t1\n", comm, pid);
    fp_file(dir, pid, "status", v);
}

static inline void fp_cgroup(const char *dir, long pid, const char *cg)
{
    char v[512];

    snprintf(v, sizeof(v), "0::%s\n", cg);
    fp_file(dir, pid, "cgroup", v);
}

static inline void fp_comm(const char *dir, long pid, const char *comm)
{
    char v[64];

    snprintf(v, sizeof(v), "%s\n", comm);
    fp_file(dir, pid, "comm", v);
}

static inline void fp_adj(const char *dir, long pid, int adj)
{
    char v[16];

    snprintf(v, sizeof(v), "%d\n", adj);
    fp_file(dir, pid, "oom_score_adj", v);
}

static inline void fp_proc(const char *dir, long pid, const char *comm, long anon_kib, const char *cg, int adj)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%ld", dir, pid);
    mkdir(p, 0700);
    fp_status(dir, pid, comm, anon_kib);
    fp_comm(dir, pid, comm);
    fp_cgroup(dir, pid, cg);
    fp_adj(dir, pid, adj);
}

static inline void fp_rm(const char *dir, long pid)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%ld", dir, pid);
    fp_run("rm -rf '%s'", p);
}

/* 하위 cgroup 폴더를 상위부터 만들고 cgroup.procs에 procs를 쓴다(NULL이면 파일을 만들지 않는다) */
static inline void fp_cg(const char *root, const char *rel, const char *procs)
{
    char p[512];
    size_t n = strlen(rel);

    for (size_t i = 1; i <= n; i++) {
        if (rel[i] == '/' || rel[i] == '\0') {
            snprintf(p, sizeof(p), "%s/%.*s", root, (int)i, rel);
            mkdir(p, 0700);
        }
    }
    if (procs != NULL) {
        snprintf(p, sizeof(p), "%s/%s/cgroup.procs", root, rel);
        fp_write(p, procs);
    }
}

#endif /* TG_FAKEPROC_H */
