/*
 * targets.c - 종료 후보 프로세스 표 구현
 *
 * 스캔 스레드에서 도는 코드다. 힙 할당과 stdio를 쓰지 않는다.
 */
#include "targets.h"

#include <errno.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "procfs.h"
#include "procinfo.h"

/* linux_dirent64의 배치: d_ino(8) d_off(8) d_reclen(2) d_type(1) d_name[] */
#define DIRENT_RECLEN_OFF 16
#define DIRENT_NAME_OFF 19

void tg_targets_init(struct tg_targets *t)
{
    memset(t, 0, sizeof(*t));
    t->extra = (struct tg_protect_extra){"", ""};
}

const struct tg_target *tg_targets_find(const struct tg_targets *t, uint64_t pid)
{
    if (t == NULL)
        return NULL;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->t[i].pid == pid)
            return &t->t[i];
    }
    return NULL;
}

/* keep에 같은 fd로 살아 있는 항목인가 */
static bool live_in(const struct tg_targets *keep, const struct tg_target *e)
{
    const struct tg_target *k = tg_targets_find(keep, e->pid);

    return k != NULL && k->pidfd == e->pidfd;
}

void tg_targets_release(struct tg_targets *t, const struct tg_targets *keep)
{
    for (uint32_t i = 0; i < t->n; i++) {
        struct tg_target *e = &t->t[i];

        if (live_in(keep, e))
            continue;
        close(e->pidfd);
        close(e->status_fd);
        e->pidfd = -1;
        e->status_fd = -1;
    }
    t->n = 0;
    t->skipped = 0;
    t->unopened = 0;
    t->incomplete_ns = 0;
    t->watch_gen = 0;
}

/* 0이면 읽었다. -ESRCH면 끝났거나 익명 메모리가 없다(종료 중, 커널 스레드). 그 밖의 음수는 일시적일 수 있다 */
static int read_anon(int status_fd, char *buf, size_t cap, size_t *len, uint64_t *bytes)
{
    uint64_t kib = 0;
    int rc = tg_read_fd(status_fd, buf, cap, len);

    if (rc != 0)
        return tg_proc_gone(rc) ? -ESRCH : rc;
    if (!tg_status_anon(buf, *len, &kib))
        return -ESRCH;
    *bytes = kib * 1024;
    return 0;
}

/*
 * 가득 찬 표에서 뺄 항목을 고른다: cur에서 옮겨 온 것 중 min_bytes 미만이면서 가장 작은 것. 없으면 -1.
 * 이번에 새로 연 항목은 빼지 않는다(cur에 없어 fd를 닫을 곳이 없어진다).
 */
static int find_small(const struct tg_targets *next, const struct tg_targets *cur, char *buf, size_t cap)
{
    uint64_t least = next->min_bytes;
    int found = -1;

    for (uint32_t i = 0; i < next->n; i++) {
        uint64_t bytes = 0;
        size_t len = 0;
        int rc;

        if (!live_in(cur, &next->t[i]))
            continue;
        rc = read_anon(next->t[i].status_fd, buf, cap, &len, &bytes);
        if (rc == -ESRCH)
            bytes = 0; /* 끝난 항목은 먼저 뺀다 */
        else if (rc != 0)
            continue; /* 크기를 모르는 항목은 빼지 않는다. 원인일 수 있다 */
        if (bytes < least) {
            least = bytes;
            found = (int)i;
        }
    }
    return found;
}

/* /proc에서 찾은 PID 하나를 검사해, 아직 next에 없는 후보면 담는다. buf는 cap바이트의 임시 공간이다. */
static void add_entry(struct tg_targets *next, const struct tg_targets *cur, int proc_fd, uint64_t pid,
                      uint64_t now_ns, char *buf, size_t cap)
{
    struct tg_target e = {.pid = pid, .first_seen_ns = now_ns, .protect = TG_PROTECT_UNKNOWN, .pidfd = -1};
    uint64_t bytes = 0;
    size_t len = 0;
    int slot = (int)next->n;
    int rc;

    if (tg_targets_find(next, pid) != NULL)
        return; /* 직전 표에서 옮겨 온 후보다 */

    e.status_fd = tg_proc_open(proc_fd, pid, "status");
    if (e.status_fd < 0) {
        if (!tg_proc_gone(e.status_fd))
            next->unopened++;
        return;
    }
    rc = read_anon(e.status_fd, buf, cap, &len, &bytes);
    /* 종료 자격에 못 미치는 크기는 담지 않는다. 커지면 다음 스캔에서 담는다 */
    if (rc != 0 || bytes < next->min_bytes)
        goto drop;

    if (next->n >= TG_MAX_TARGETS) {
        slot = find_small(next, cur, buf, cap);
        if (slot < 0) {
            next->skipped++;
            goto drop;
        }
    }

    e.pidfd = tg_pidfd_open(pid);
    if (e.pidfd < 0) {
        /* -EINVAL은 그 사이 PID가 스레드의 번호로 재사용된 것이다 */
        rc = tg_proc_gone(e.pidfd) || e.pidfd == -EINVAL ? -ESRCH : e.pidfd;
        goto drop;
    }
    /* status_fd의 프로세스가 아직 살아 있으면 그동안 PID가 재사용되지 않았고, pidfd도 같은 프로세스다 */
    rc = read_anon(e.status_fd, buf, cap, &len, &bytes);
    if (rc != 0)
        goto drop;
    tg_status_comm(buf, len, e.comm, sizeof(e.comm));

    /* 빼는 항목의 fd는 cur가 들고 있으므로 여기서 닫지 않는다 */
    next->t[slot] = e;
    if (slot == (int)next->n)
        next->n++;
    return;

drop:
    if (rc != 0 && rc != -ESRCH)
        next->unopened++;
    close(e.status_fd);
    if (e.pidfd >= 0)
        close(e.pidfd);
}

/* 디렉터리를 한 번 훑는다. */
static int scan_pass(struct tg_targets *next, const struct tg_targets *cur, int proc_fd, uint64_t now_ns,
                     char *tmp, size_t cap)
{
    char buf[4096];

    if (lseek(proc_fd, 0, SEEK_SET) < 0)
        return -errno;
    for (;;) {
        long n = syscall(SYS_getdents64, proc_fd, buf, sizeof(buf));

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -errno;
        if (n == 0)
            return 0;

        for (long off = 0; off < n;) {
            uint16_t reclen;
            uint64_t pid;

            if (n - off < DIRENT_NAME_OFF + 1)
                return -EIO;
            memcpy(&reclen, buf + off + DIRENT_RECLEN_OFF, sizeof(reclen));
            if (reclen < DIRENT_NAME_OFF + 1 || reclen > n - off)
                return -EIO;
            if (memchr(buf + off + DIRENT_NAME_OFF, '\0', (size_t)reclen - DIRENT_NAME_OFF) == NULL)
                return -EIO;
            if (tg_parse_pid(buf + off + DIRENT_NAME_OFF, &pid))
                add_entry(next, cur, proc_fd, pid, now_ns, tmp, cap);
            off += reclen;
        }
    }
}

/*
 * 직전 표의 항목은 fd를 들고 있으므로 폴더를 훑지 않고 바로 확인해 먼저 옮긴다. 그래서 새 항목이
 * 먼저 자리를 차지해 기존 항목이 밀려나는 일이 없다. 폴더는 새 항목을 찾느라 한 번만 훑는다.
 */
int tg_targets_rebuild(struct tg_targets *next, const struct tg_targets *cur, int proc_fd, uint64_t now_ns)
{
    char tmp[TG_STATUS_BUF];
    int rc;

    tg_targets_release(next, cur);

    for (uint32_t i = 0; cur != NULL && i < cur->n; i++) {
        uint64_t bytes = 0;
        size_t len = 0;

        if (read_anon(cur->t[i].status_fd, tmp, sizeof(tmp), &len, &bytes) != -ESRCH)
            next->t[next->n++] = cur->t[i];
    }

    rc = scan_pass(next, cur, proc_fd, now_ns, tmp, sizeof(tmp));
    if (rc != 0) {
        tg_targets_release(next, cur);
        return rc;
    }

    /* 이미 있던 항목도 다시 본다. 프로세스는 다른 cgroup으로 옮겨질 수 있고 oom_score_adj도 바뀔 수 있다 */
    for (uint32_t i = 0; i < next->n; i++) {
        struct tg_target *e = &next->t[i];

        e->protect = (uint8_t)tg_protect_process(proc_fd, e->pid, &next->extra, e->unit, sizeof(e->unit));
        /* 읽는 사이 끝나고 PID가 재사용됐으면 다른 프로세스를 본 것이다 */
        if (tg_pidfd_signal(e->pidfd, 0) == -ESRCH)
            e->protect = TG_PROTECT_GONE;
        else if (e->protect == TG_PROTECT_GONE)
            e->protect = TG_PROTECT_UNKNOWN; /* 살아 있는데 파일이 없다 */
    }
    return 0;
}
