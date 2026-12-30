/*
 * test_procpick.c - 후보 cgroup 안에서 원인 프로세스 고르기 단위 테스트
 *
 * pidfd는 실제 프로세스에만 열리므로 잠든 자식 프로세스를 실제로 띄운다. 그 PID 이름으로 가짜 /proc
 * (<pid>/cgroup, oom_score_adj, status)과 가짜 cgroup 트리(cgroup.procs, memory.oom.group)를 만들어
 * 소속, 메모리, 부모를 마음대로 정한다.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "procpick.h"
#include "tg_test.h"

#define NKIDS 6
#define FAKE_INIT 1 /* 가짜 /proc에서 후보 밖의 부모 */

static char root[64];
static char proc_dir[96];
static char cg_dir[96];
static pid_t kids[NKIDS];

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    TG_CHECK(fd >= 0);
    if (fd >= 0) {
        TG_CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
        close(fd);
    }
}

static void rm_rf(const char *path)
{
    char cmd[256];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
    if (system(cmd) != 0)
        fprintf(stderr, "  정리 실패: %s\n", path);
}

/* 가짜 프로세스: cgroup 경로, oom_score_adj, 부모, RssAnon(KiB). anon_kib < 0이면 RssAnon 줄을 넣지 않는다 */
static void mk_proc(long pid, const char *cg, int adj, long ppid, long anon_kib)
{
    char p[192];
    char v[512];

    snprintf(p, sizeof(p), "%s/%ld", proc_dir, pid);
    mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/%ld/cgroup", proc_dir, pid);
    snprintf(v, sizeof(v), "0::%s\n", cg);
    write_file(p, v);
    snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", proc_dir, pid);
    snprintf(v, sizeof(v), "%d\n", adj);
    write_file(p, v);
    snprintf(p, sizeof(p), "%s/%ld/status", proc_dir, pid);
    if (anon_kib >= 0)
        snprintf(v, sizeof(v),
                 "Name:\tpython\nState:\tS (sleeping)\nTgid:\t%ld\nPid:\t%ld\nPPid:\t%ld\n"
                 "VmRSS:\t  %ld kB\nRssAnon:\t  %ld kB\nRssFile:\t    100 kB\nThreads:\t1\n",
                 pid, pid, ppid, anon_kib + 100, anon_kib);
    else
        snprintf(v, sizeof(v), "Name:\tzombie\nState:\tZ (zombie)\nPPid:\t%ld\nThreads:\t1\n", ppid);
    write_file(p, v);
}

/* rel 경로의 cgroup 폴더를 만들고 cgroup.procs에 text를 쓴다. 폴더는 상위부터 만든다 */
static void mk_cg(const char *rel, const char *procs_text)
{
    char p[512];
    size_t n = strlen(rel);

    for (size_t i = 1; i <= n; i++) {
        if (rel[i] == '/' || rel[i] == '\0') {
            snprintf(p, sizeof(p), "%s/%.*s", cg_dir, (int)i, rel);
            mkdir(p, 0700);
        }
    }
    snprintf(p, sizeof(p), "%s/%s/cgroup.procs", cg_dir, rel);
    write_file(p, procs_text);
}

static void set_oom_group(const char *rel, const char *v)
{
    char p[256];

    snprintf(p, sizeof(p), "%s/%s/memory.oom.group", cg_dir, rel);
    write_file(p, v);
}

static void reset_tree(void)
{
    rm_rf(proc_dir);
    rm_rf(cg_dir);
    mkdir(proc_dir, 0700);
    mkdir(cg_dir, 0700);
    /* 후보 밖의 부모 */
    mk_proc(FAKE_INIT, "/init.scope", 0, 0, 1000);
}

static void pick_ref(const char *name, int ref_fd, uint64_t budget, struct tg_pick *out)
{
    char cg[160];
    int pfd = open(proc_dir, O_RDONLY | O_DIRECTORY);
    int dfd = open(cg_dir, O_RDONLY | O_DIRECTORY);

    snprintf(cg, sizeof(cg), "/sys.slice/%s", name);
    tg_pick_process(pfd, dfd, name, ref_fd, cg, budget, out);
    close(pfd);
    close(dfd);
}

static void pick(const char *name, uint64_t budget, struct tg_pick *out)
{
    pick_ref(name, -1, budget, out);
}

static char *procs(char *buf, size_t cap, int a, int b, int c)
{
    int idx[3] = {a, b, c};
    size_t n = 0;

    buf[0] = '\0';
    for (int i = 0; i < 3; i++) {
        if (idx[i] < 0)
            continue;
        n += (size_t)snprintf(buf + n, cap - n, "%ld\n", (long)kids[idx[i]]);
    }
    return buf;
}

/* 메인(작음) + 워커 둘. big 워커가 압도적이면 그 워커 하나 */
static void test_one(void)
{
    struct tg_pick r;
    char text[96];
    long main_pid = kids[0];

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, main_pid, 20000);
    mk_proc(kids[2], "/sys.slice/cand", 0, main_pid, 600000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, 2));

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    TG_CHECK(r.pidfd >= 0);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[2]);
    TG_CHECK_EQ_U64(r.ppid, (uint64_t)main_pid);
    TG_CHECK_EQ_U64(r.anon_kib, 600000);
    TG_CHECK_EQ_U64(r.total_kib, 630000);
    TG_CHECK_EQ_U64(r.nproc, 3);
    TG_CHECK_EQ_U64(r.nprotected, 0);
    TG_CHECK_EQ_U64(tg_pick_share_x100(&r), 9523);
    TG_CHECK(r.err == 0);
    tg_pick_release(&r);
    TG_CHECK(r.pidfd == -1);
    tg_pick_release(&r); /* 두 번 불러도 된다 */
}

/* 자식이 끝나기를 최대 5초 기다린다. 끝나지 않으면 직접 죽여 거두고 false(테스트가 멈추지 않게 한다) */
static bool wait_exit(pid_t p, int *status)
{
    for (int i = 0; i < 500; i++) {
        pid_t w = waitpid(p, status, WNOHANG);

        if (w == p)
            return true;
        if (w < 0)
            return false;
        usleep(10000);
    }
    kill(p, SIGKILL);
    waitpid(p, status, 0);
    return false;
}

/* 고른 pidfd로 실제 종료하면 그 자식이 SIGKILL로 끝난다 */
static void test_kill_via_pidfd(void)
{
    struct tg_pick r;
    char text[96];
    int status = 0;
    pid_t victim = fork();

    if (victim == 0) {
        pause();
        _exit(0);
    }
    TG_CHECK(victim > 0);
    if (victim < 0)
        return;
    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(victim, "/sys.slice/cand", 0, kids[0], 500000);
    snprintf(text, sizeof(text), "%ld\n%ld\n", (long)kids[0], (long)victim);
    mk_cg("cand", text);

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)victim);
    TG_CHECK(tg_pidfd_signal(r.pidfd, SIGKILL) == 0);
    TG_CHECK(wait_exit(victim, &status));
    TG_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    /* 거둔 뒤에는 같은 손잡이로 보낸 신호가 실패만 하고 다른 프로세스에 가지 않는다 */
    TG_CHECK(tg_pidfd_signal(r.pidfd, SIGKILL) == -ESRCH);
    tg_pick_release(&r);
}

/* 1등이 절반 미만이면 하나만 죽이지 않는다 */
static void test_not_dominant(void)
{
    struct tg_pick r;
    char text[96];

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 100000);
    mk_proc(kids[2], "/sys.slice/cand", 0, kids[0], 100000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, 2));

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_NOT_DOMINANT);
    TG_CHECK(r.pidfd == -1);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[1]); /* 동률이면 먼저 읽은 것 */
    TG_CHECK_EQ_U64(r.total_kib, 210000);

    /* 정확히 절반이면 통과한다 */
    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 50000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 100000);
    mk_proc(kids[2], "/sys.slice/cand", 0, kids[0], 50000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, 2));
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    tg_pick_release(&r);
}

/* 1등이 메인(부모가 후보 밖)이면 통째 */
static void test_main(void)
{
    struct tg_pick r;
    char text[96];

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 600000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 20000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, -1));

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_MAIN);
    TG_CHECK(r.pidfd == -1);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[0]);

    /* 부모 정보를 읽을 수 없으면(가짜 /proc에 없음) 확인하지 못한 것이다 */
    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, 99999, 600000);
    mk_cg("cand", procs(text, sizeof(text), 0, -1, -1));
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == ENOENT);
}

/* memory.oom.group=1이면 프로세스를 읽지 않고 통째 */
static void test_oom_group(void)
{
    struct tg_pick r;
    char text[96];

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 600000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, -1));
    set_oom_group("cand", "1\n");
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_OOM_GROUP);
    TG_CHECK_EQ_U64(r.nproc, 0);

    set_oom_group("cand", "0\n");
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    tg_pick_release(&r);

    set_oom_group("cand", "x\n");
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
}

/* 보호 프로세스는 1등 후보가 아니지만 합계에는 들어간다. 모두 보호면 고를 것이 없다 */
static void test_protected(void)
{
    struct tg_pick r;
    char text[96];

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", -1000, kids[0], 900000);
    mk_proc(kids[2], "/sys.slice/cand", 0, kids[0], 500000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, 2));
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_NOT_DOMINANT); /* 500/1410 */
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[2]);
    TG_CHECK_EQ_U64(r.nprotected, 1);
    TG_CHECK_EQ_U64(r.total_kib, 1410000);

    mk_proc(kids[1], "/sys.slice/cand", -1000, kids[0], 100000);
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE); /* 500/610 */
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[2]);
    tg_pick_release(&r);

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", -1000, FAKE_INIT, 10000);
    mk_cg("cand", procs(text, sizeof(text), 0, -1, -1));
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_NO_PROCESS);

    reset_tree();
    mk_cg("cand", "");
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_NO_PROCESS);
}

/* 프로세스가 하위 cgroup에만 있어도 찾는다(중간 cgroup의 cgroup.procs는 비어 있다) */
static void test_subtree(void)
{
    struct tg_pick r;
    char text[96];

    reset_tree();
    mk_cg("cand", "");
    mk_proc(kids[0], "/sys.slice/cand/session.scope", -1000, FAKE_INIT, 5000);
    mk_cg("cand/session.scope", procs(text, sizeof(text), 0, -1, -1));
    mk_proc(kids[1], "/sys.slice/cand/user.service/init.scope", 0, FAKE_INIT, 8000);
    mk_cg("cand/user.service/init.scope", procs(text, sizeof(text), 1, -1, -1));
    mk_proc(kids[2], "/sys.slice/cand/user.service/app.slice/job.service", 0, kids[1], 1900000);
    mk_cg("cand/user.service/app.slice/job.service", procs(text, sizeof(text), 2, -1, -1));
    mk_cg("cand/user.service", "");
    mk_cg("cand/user.service/app.slice", "");

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[2]);
    TG_CHECK_EQ_U64(r.nproc, 3);
    TG_CHECK_EQ_U64(r.nprotected, 1);
    TG_CHECK_EQ_U64(r.total_kib, 1913000);
    tg_pick_release(&r);
}

/* 깊이 상한 아래에 하위 cgroup이 더 있으면 다 읽지 못한 것이다 */
static void test_depth_limit(void)
{
    struct tg_pick r;
    char rel[256] = "cand";

    reset_tree();
    mk_cg("cand", "");
    for (int d = 0; d < TG_PICK_MAX_DEPTH + 1; d++) {
        strcat(rel, "/d");
        mk_cg(rel, "");
    }
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == ELOOP);
}

/* 사라진 PID, 다른 cgroup으로 옮겨진 프로세스, 이름이 앞부분만 같은 cgroup은 건너뛴다 */
static void test_skip_gone_and_moved(void)
{
    struct tg_pick r;
    char text[160];
    int status = 0;
    pid_t dead = fork();

    if (dead == 0)
        _exit(0);
    TG_CHECK(dead > 0);
    if (dead < 0)
        return;
    TG_CHECK(waitpid(dead, &status, 0) == dead); /* 거둔 PID: pidfd를 열 수 없다 */

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand2", 0, kids[0], 900000);  /* 앞부분만 같은 다른 cgroup */
    mk_proc(kids[2], "/sys.slice/other", 0, kids[0], 900000);  /* 옮겨졌다 */
    mk_proc(kids[3], "/sys.slice/cand", 0, kids[0], 300000);
    mk_proc(kids[4], "/sys.slice/cand", 0, kids[0], -1);       /* 좀비: RssAnon 없음 */
    snprintf(text, sizeof(text), "%ld\n%ld\n%ld\n%ld\n%ld\n%ld", (long)kids[0], (long)dead,
             (long)kids[1], (long)kids[2], (long)kids[3], (long)kids[4]); /* 마지막 줄바꿈 없음 */
    mk_cg("cand", text);

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[3]);
    TG_CHECK_EQ_U64(r.nproc, 3);
    TG_CHECK_EQ_U64(r.total_kib, 310000);
    tg_pick_release(&r);

    /* 가짜 /proc에 파일이 없는 프로세스도 그 사이 사라진 것으로 본다 */
    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[3], "/sys.slice/cand", 0, kids[0], 300000);
    mk_cg("cand", procs(text, sizeof(text), 0, 5, 3));
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    TG_CHECK_EQ_U64(r.nproc, 2);
    tg_pick_release(&r);
}

/* 형식 오류와 시간 예산 */
/* 샘플링한 cgroup 인스턴스(memory.current)와 다르면 고르지 않는다 */
static void test_instance_check(void)
{
    struct tg_pick r;
    char text[96];
    char p[256];
    int same;
    int other;

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 600000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, -1));
    mk_cg("old", "");
    snprintf(p, sizeof(p), "%s/cand/memory.current", cg_dir);
    write_file(p, "0\n");
    same = open(p, O_RDONLY);
    snprintf(p, sizeof(p), "%s/old/memory.current", cg_dir);
    write_file(p, "0\n");
    other = open(p, O_RDONLY); /* 지워지기 전 인스턴스를 들고 있는 상황을 흉내 낸다 */
    TG_CHECK(same >= 0 && other >= 0);

    pick_ref("cand", same, TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_ONE);
    TG_CHECK_EQ_U64(r.pid, (uint64_t)kids[1]);
    tg_pick_release(&r);

    pick_ref("cand", other, TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == ESTALE);
    TG_CHECK(r.pidfd < 0);

    close(same);
    close(other);
}

/* 순회 도중 cgroup이 교체되는 순서를 재현한다: 마지막 프로세스의 status를 FIFO로 두어 순회를 그 자리에 세운다 */
struct swap_arg {
    char fifo[256];
    char status[512];
};

static void *swap_during_walk(void *p)
{
    struct swap_arg *a = p;
    char from[256];
    char to[256];
    int fd = open(a->fifo, O_WRONLY); /* 피커가 status를 열 때까지 기다린다 */

    /* 그 사이 예전 cgroup은 사라지고 같은 이름의 새 cgroup이 생긴다 */
    snprintf(from, sizeof(from), "%s/cand", cg_dir);
    snprintf(to, sizeof(to), "%s/cand_old", cg_dir);
    rename(from, to);
    mk_cg("cand", "");
    snprintf(to, sizeof(to), "%s/cand/memory.current", cg_dir);
    write_file(to, "0\n");
    if (fd >= 0) {
        if (write(fd, a->status, strlen(a->status)) < 0)
            perror("write fifo");
        close(fd);
    }
    return NULL;
}

static void test_instance_swapped_during_walk(void)
{
    struct tg_pick r;
    struct swap_arg a;
    pthread_t th;
    char text[96];
    char p[256];
    int ref;

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 600000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, -1));
    snprintf(p, sizeof(p), "%s/cand/memory.current", cg_dir);
    write_file(p, "0\n");
    ref = open(p, O_RDONLY); /* 샘플링 때 연 예전 인스턴스 */
    TG_CHECK(ref >= 0);

    snprintf(a.fifo, sizeof(a.fifo), "%s/%ld/status", proc_dir, (long)kids[1]);
    snprintf(a.status, sizeof(a.status),
             "Name:\tpython\nPid:\t%ld\nPPid:\t%ld\nRssAnon:\t  600000 kB\n", (long)kids[1], (long)kids[0]);
    unlink(a.fifo);
    TG_CHECK(mkfifo(a.fifo, 0600) == 0);
    int made = pthread_create(&th, NULL, swap_during_walk, &a);
    TG_CHECK(made == 0);
    if (made != 0) {
        /* 쓰는 쪽이 없으면 피커가 FIFO를 열다 멈추므로 부르지 않는다 */
        unlink(a.fifo);
        close(ref);
        return;
    }

    pick_ref("cand", ref, TG_PICK_BUDGET_NS, &r);
    /* 피커가 status를 열지 않고 끝났더라도 쓰는 쪽이 멈추지 않게 읽는 쪽을 한 번 열어 준다 */
    int unblock = open(a.fifo, O_RDONLY | O_NONBLOCK);
    pthread_join(th, NULL);
    if (unblock >= 0)
        close(unblock);
    /* 순회 전 확인은 통과했지만, 고른 뒤 다시 보니 다른 인스턴스이므로 버린다 */
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == ESTALE);
    TG_CHECK(r.pidfd < 0);

    close(ref);
    snprintf(p, sizeof(p), "%s/cand_old", cg_dir);
    rm_rf(p);
}

static void test_errors_and_budget(void)
{
    struct tg_pick r;
    char text[96];
    char p[256];

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 600000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, -1));

    pick("cand", 0, &r);
    TG_CHECK(r.verdict == TG_PICK_TIMEOUT);
    /* 읽을 프로세스가 없어도 예산을 넘겼으면 NO_PROCESS가 아니라 TIMEOUT이다 */
    mk_cg("empty", "");
    pick("empty", 0, &r);
    TG_CHECK(r.verdict == TG_PICK_TIMEOUT);
    pick("empty", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_NO_PROCESS);
    TG_CHECK(r.pidfd == -1);

    mk_cg("cand", "12x\n");
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);

    mk_cg("cand", procs(text, sizeof(text), 0, 1, -1));
    snprintf(p, sizeof(p), "%s/%ld/oom_score_adj", proc_dir, (long)kids[1]);
    write_file(p, "abc\n");
    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == EINVAL);

    pick("missing", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == ENOENT);

    tg_pick_process(-1, -1, "cand", -1, "/x", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(strcmp(tg_pick_verdict_name(TG_PICK_NOT_DOMINANT), "not_dominant") == 0);
}

/*
 * 원인의 보조 그룹이 많아 status가 읽기 버퍼보다 길다. RssAnon 줄은 Groups 줄보다 뒤에 있어 잘린다.
 * 원인의 메모리를 0으로 보고 다른 프로세스를 고르면 안 된다.
 */
static void test_long_status_is_incomplete(void)
{
    struct tg_pick r;
    char text[96];
    char p[256];
    char status[8192];
    size_t n;

    reset_tree();
    mk_proc(kids[0], "/sys.slice/cand", 0, FAKE_INIT, 10000);
    mk_proc(kids[1], "/sys.slice/cand", 0, kids[0], 400000);
    mk_proc(kids[2], "/sys.slice/cand", 0, kids[0], 60000);
    mk_cg("cand", procs(text, sizeof(text), 0, 1, 2));

    n = (size_t)snprintf(status, sizeof(status), "Name:\tpython\nPPid:\t%ld\nGroups:\t", (long)kids[0]);
    for (int i = 0; i < 1000; i++)
        n += (size_t)snprintf(status + n, sizeof(status) - n, "%d ", 1000 + i);
    snprintf(status + n, sizeof(status) - n, "\nRssAnon:\t  400000 kB\n");
    snprintf(p, sizeof(p), "%s/%ld/status", proc_dir, (long)kids[1]);
    write_file(p, status);

    pick("cand", TG_PICK_BUDGET_NS, &r);
    TG_CHECK(r.verdict == TG_PICK_INCOMPLETE);
    TG_CHECK(r.err == ENOBUFS);
    TG_CHECK(r.pidfd == -1);
    tg_pick_release(&r);
}

int main(void)
{
    snprintf(root, sizeof(root), "/tmp/tg_pick_XXXXXX");
    if (mkdtemp(root) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(proc_dir, sizeof(proc_dir), "%s/proc", root);
    snprintf(cg_dir, sizeof(cg_dir), "%s/cg", root);

    for (int i = 0; i < NKIDS; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            pause();
            _exit(0);
        }
        if (kids[i] < 0) {
            /* -1을 남기면 정리 단계의 kill(-1)이 다른 프로세스까지 죽인다 */
            perror("fork");
            for (int k = 0; k < i; k++) {
                kill(kids[k], SIGKILL);
                waitpid(kids[k], NULL, 0);
            }
            rm_rf(root);
            return 1;
        }
    }

    TG_RUN(test_one);
    TG_RUN(test_kill_via_pidfd);
    TG_RUN(test_not_dominant);
    TG_RUN(test_main);
    TG_RUN(test_oom_group);
    TG_RUN(test_protected);
    TG_RUN(test_subtree);
    TG_RUN(test_depth_limit);
    TG_RUN(test_skip_gone_and_moved);
    TG_RUN(test_instance_check);
    TG_RUN(test_instance_swapped_during_walk);
    TG_RUN(test_errors_and_budget);
    TG_RUN(test_long_status_is_incomplete);

    for (int i = 0; i < NKIDS; i++) {
        kill(kids[i], SIGKILL);
        waitpid(kids[i], NULL, 0);
    }
    rm_rf(root);
    return tg_test_finish();
}
