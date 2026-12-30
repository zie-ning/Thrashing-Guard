/*
 * procpick.c - 후보 cgroup 안에서 원인 프로세스 하나 고르기 구현
 *
 * 핵심 경로: 할당 금지. 이 파일의 함수는 힙과 stdio를 쓰지 않는다.
 */
#include "procpick.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "killer.h"
#include "mono.h"

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

/* linux_dirent64의 배치: d_ino(8) d_off(8) d_reclen(2) d_type(1) d_name[] */
#define DIRENT_RECLEN_OFF 16
#define DIRENT_TYPE_OFF 18
#define DIRENT_NAME_OFF 19

#define OOM_ADJ_PROTECTED (-1000)
#define PID_MAX_SANE 4294967295ull
#define PROC_BUF 4096

/* 훑는 동안의 상태 */
struct walk {
    int proc_fd;
    const char *cg;
    size_t cglen;
    uint64_t deadline_ns;
    struct tg_pick *out;
    int top_fd;
    uint64_t top_pid;
    uint64_t top_ppid;
    uint64_t top_anon;
};

/* 훑기를 멈추는 이유. 0이면 계속한다. */
enum { WALK_OK = 0, WALK_INCOMPLETE, WALK_TIMEOUT };

int tg_pidfd_signal(int pidfd, int sig)
{
    if (syscall(SYS_pidfd_send_signal, pidfd, sig, NULL, 0) != 0)
        return -errno;
    return 0;
}

static int pidfd_open(uint64_t pid)
{
    long fd = syscall(SYS_pidfd_open, (pid_t)pid, 0);

    return fd < 0 ? -errno : (int)fd;
}

/* "<pid>/<file>"을 만든다. 넘치면 0. */
static size_t proc_path(char *out, size_t cap, uint64_t pid, const char *file)
{
    char digits[24];
    size_t nd = 0;
    size_t n = 0;
    size_t fl = strlen(file);

    do {
        digits[nd++] = (char)('0' + pid % 10);
        pid /= 10;
    } while (pid > 0 && nd < sizeof(digits));
    if (nd > sizeof(digits))
        nd = sizeof(digits);
    if (nd + 1 + fl + 1 > cap)
        return 0;
    for (size_t i = nd; i > 0; i--)
        out[n++] = digits[i - 1];
    out[n++] = '/';
    memcpy(out + n, file, fl + 1);
    return n + fl;
}

/*
 * dfd 아래 파일 하나를 읽는다. 성공 0, 실패 시 음수 errno. buf는 NUL로 끝난다.
 * 버퍼보다 길면 -ENOBUFS다. 앞부분만 믿으면 잘린 RssAnon을 0으로 보고 엉뚱한 프로세스를 고를 수 있다.
 */
static int read_at(int dfd, const char *path, char *buf, size_t cap, size_t *len)
{
    size_t n = 0;
    int fd;

    do {
        fd = openat(dfd, path, O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return -errno;
    for (;;) {
        char probe;
        bool full = n == cap - 1;
        ssize_t r = read(fd, full ? &probe : buf + n, full ? 1 : cap - 1 - n);

        if (r < 0) {
            int err = errno;

            if (err == EINTR)
                continue;
            close(fd);
            return -err;
        }
        if (r == 0)
            break;
        if (full) {
            close(fd);
            return -ENOBUFS;
        }
        n += (size_t)r;
    }
    close(fd);
    buf[n] = '\0';
    *len = n;
    return 0;
}

static int read_proc(int proc_fd, uint64_t pid, const char *file, char *buf, size_t cap,
                     size_t *len)
{
    char path[64];

    if (proc_path(path, sizeof(path), pid, file) == 0)
        return -ENAMETOOLONG;
    return read_at(proc_fd, path, buf, cap, len);
}

/* 프로세스가 그 사이 사라진 경우의 errno인가 */
static bool gone_err(int rc)
{
    return rc == -ENOENT || rc == -ESRCH;
}

/* /proc/<pid>/cgroup 내용에서 cgroup v2 줄("0::<경로>")이 cg와 같거나 그 아래인가 */
static bool in_cgroup(const char *buf, size_t len, const char *cg, size_t cglen)
{
    size_t i = 0;

    while (i < len) {
        size_t e = i;

        while (e < len && buf[e] != '\n')
            e++;
        if (e - i >= 3 && buf[i] == '0' && buf[i + 1] == ':' && buf[i + 2] == ':') {
            const char *p = buf + i + 3;
            size_t pl = e - i - 3;

            if (pl < cglen || memcmp(p, cg, cglen) != 0)
                return false;
            return pl == cglen || p[cglen] == '/';
        }
        i = e + 1;
    }
    return false;
}

/* 줄 머리가 key인 줄의 첫 숫자를 읽는다(예: "RssAnon:\t  123 kB"). 없으면 false. */
static bool status_field(const char *buf, size_t len, const char *key, uint64_t *out)
{
    size_t kl = strlen(key);
    size_t i = 0;

    while (i < len) {
        size_t e = i;

        while (e < len && buf[e] != '\n')
            e++;
        if (e - i > kl && memcmp(buf + i, key, kl) == 0) {
            size_t p = i + kl;
            uint64_t v = 0;
            bool any = false;

            while (p < e && (buf[p] == ' ' || buf[p] == '\t'))
                p++;
            for (; p < e && buf[p] >= '0' && buf[p] <= '9'; p++) {
                v = v * 10 + (uint64_t)(buf[p] - '0');
                any = true;
                if (v > PID_MAX_SANE * 1024ull)
                    return false;
            }
            if (!any)
                return false;
            *out = v;
            return true;
        }
        i = e + 1;
    }
    return false;
}

/* 부호 있는 10진수 한 개를 읽는다(oom_score_adj). */
static bool parse_long(const char *buf, size_t len, long *out)
{
    size_t i = 0;
    bool neg = false;
    long v = 0;
    bool any = false;

    if (i < len && buf[i] == '-') {
        neg = true;
        i++;
    }
    for (; i < len && buf[i] >= '0' && buf[i] <= '9'; i++) {
        v = v * 10 + (buf[i] - '0');
        any = true;
        if (v > 100000)
            return false;
    }
    if (!any)
        return false;
    for (; i < len; i++) {
        if (buf[i] != '\n' && buf[i] != ' ' && buf[i] != '\0')
            return false;
    }
    *out = neg ? -v : v;
    return true;
}

static int incomplete(struct walk *w, int rc)
{
    if (w->out->err == 0)
        w->out->err = rc < 0 ? -rc : EIO;
    return WALK_INCOMPLETE;
}

/* 프로세스 하나를 확인한다. 그 사이 사라졌거나 후보 밖으로 옮겨졌으면 건너뛴다. */
static int visit_pid(struct walk *w, uint64_t pid)
{
    char buf[PROC_BUF];
    size_t len = 0;
    uint64_t ppid = 0;
    uint64_t anon = 0;
    long adj = 0;
    int fd;
    int rc;

    if (tg_now_ns() >= w->deadline_ns)
        return WALK_TIMEOUT;

    /* 손잡이를 먼저 잡는다. 이후 읽는 값이 이 프로세스의 것인지 마지막에 확인한다 */
    fd = pidfd_open(pid);
    if (fd < 0)
        return fd == -ESRCH ? WALK_OK : incomplete(w, fd);

    rc = read_proc(w->proc_fd, pid, "cgroup", buf, sizeof(buf), &len);
    if (rc != 0)
        goto fail;
    if (!in_cgroup(buf, len, w->cg, w->cglen)) {
        close(fd); /* 후보 밖으로 옮겨졌다 */
        return WALK_OK;
    }

    rc = read_proc(w->proc_fd, pid, "oom_score_adj", buf, sizeof(buf), &len);
    if (rc != 0)
        goto fail;
    if (!parse_long(buf, len, &adj)) {
        rc = -EINVAL;
        goto fail;
    }

    rc = read_proc(w->proc_fd, pid, "status", buf, sizeof(buf), &len);
    if (rc != 0)
        goto fail;
    if (!status_field(buf, len, "PPid:", &ppid)) {
        rc = -EINVAL;
        goto fail;
    }
    /* 좀비처럼 주소 공간이 없는 프로세스는 RssAnon 줄이 없다. 0으로 본다 */
    if (!status_field(buf, len, "RssAnon:", &anon))
        anon = 0;

    /* 아직 살아 있으면 위에서 읽은 값은 이 프로세스의 것이다 */
    rc = tg_pidfd_signal(fd, 0);
    if (rc != 0)
        goto fail;

    w->out->nproc++;
    w->out->total_kib += anon;
    if (adj == OOM_ADJ_PROTECTED) {
        w->out->nprotected++;
        close(fd);
        return WALK_OK;
    }
    if (w->top_fd < 0 || anon > w->top_anon) {
        if (w->top_fd >= 0)
            close(w->top_fd);
        w->top_fd = fd;
        w->top_pid = pid;
        w->top_ppid = ppid;
        w->top_anon = anon;
        return WALK_OK;
    }
    close(fd);
    return WALK_OK;

fail:
    close(fd);
    return gone_err(rc) ? WALK_OK : incomplete(w, rc);
}

/* dfd의 cgroup.procs를 조각으로 읽으며 프로세스마다 확인한다. 목록을 모으지 않는다. */
static int walk_procs(struct walk *w, int dfd)
{
    char buf[1024];
    uint64_t pid = 0;
    bool in_num = false;
    int fd;
    int r;

    do {
        fd = openat(dfd, "cgroup.procs", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return incomplete(w, -errno);

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));

        if (n < 0) {
            int err = errno;

            if (err == EINTR)
                continue;
            close(fd);
            return incomplete(w, -err);
        }
        if (n == 0)
            break;
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];

            if (c >= '0' && c <= '9') {
                pid = pid * 10 + (uint64_t)(c - '0');
                in_num = true;
                if (pid > PID_MAX_SANE) {
                    close(fd);
                    return incomplete(w, -EINVAL);
                }
            } else if (c == '\n') {
                if (in_num) {
                    r = visit_pid(w, pid);
                    if (r != WALK_OK) {
                        close(fd);
                        return r;
                    }
                }
                pid = 0;
                in_num = false;
            } else {
                close(fd);
                return incomplete(w, -EINVAL); /* 예상하지 못한 형식 */
            }
        }
    }
    close(fd);
    return in_num ? visit_pid(w, pid) : WALK_OK;
}

static int walk_dir(struct walk *w, int dfd, int depth)
{
    char buf[2048];
    int r = walk_procs(w, dfd);

    if (r != WALK_OK)
        return r;

    for (;;) {
        long n = syscall(SYS_getdents64, dfd, buf, sizeof(buf));
        long off = 0;

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return incomplete(w, -errno);
        }
        if (n == 0)
            return WALK_OK;

        while (off < n) {
            uint16_t reclen;
            unsigned char type;
            const char *name;
            int sub;

            if (n - off < DIRENT_NAME_OFF + 1)
                return incomplete(w, -EINVAL);
            memcpy(&reclen, buf + off + DIRENT_RECLEN_OFF, sizeof(reclen));
            if (reclen < DIRENT_NAME_OFF + 1 || reclen > n - off)
                return incomplete(w, -EINVAL);
            type = (unsigned char)buf[off + DIRENT_TYPE_OFF];
            name = buf + off + DIRENT_NAME_OFF;
            off += reclen;

            if (type != DT_DIR && type != DT_UNKNOWN)
                continue;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
                continue;
            if (depth >= TG_PICK_MAX_DEPTH)
                return incomplete(w, -ELOOP); /* 상한 아래에 하위 cgroup이 더 있다 */

            do {
                sub = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            } while (sub < 0 && errno == EINTR);
            if (sub < 0) {
                if (errno == ENOTDIR || errno == ENOENT)
                    continue; /* 폴더가 아니거나 그 사이 사라졌다 */
                return incomplete(w, -errno);
            }
            r = walk_dir(w, sub, depth + 1);
            close(sub);
            if (r != WALK_OK)
                return r;
        }
    }
}

/* memory.oom.group 값. 1이면 1, 0이면 0, 읽지 못하면 음수 errno. 파일이 없으면 0으로 본다. */
static int read_oom_group(int dfd)
{
    char buf[16];
    size_t len = 0;
    long v = 0;
    int rc = read_at(dfd, "memory.oom.group", buf, sizeof(buf), &len);

    if (rc == -ENOENT)
        return 0;
    if (rc != 0)
        return rc;
    if (!parse_long(buf, len, &v))
        return -EINVAL;
    return v != 0 ? 1 : 0;
}

/* 1등의 부모가 후보 cgroup 안에 있는가. 안 1, 밖 0, 확인하지 못하면 음수 errno. */
static int parent_inside(struct walk *w)
{
    char buf[PROC_BUF];
    size_t len = 0;
    int rc;

    if (w->top_ppid == 0)
        return 0;
    rc = read_proc(w->proc_fd, w->top_ppid, "cgroup", buf, sizeof(buf), &len);
    if (rc != 0)
        return rc;
    return in_cgroup(buf, len, w->cg, w->cglen) ? 1 : 0;
}

/* 이름으로 다시 연 cgroup이 ref_fd와 같은 인스턴스면 0, 아니면 음수 errno(다시 만들어졌으면 -ESTALE) */
static int same_by_name(int parent_fd, const char *name, int ref_fd)
{
    int dfd;
    int r;

    do {
        dfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    } while (dfd < 0 && errno == EINTR);
    if (dfd < 0)
        return -errno;
    r = tg_cgroup_same(dfd, ref_fd);
    close(dfd);
    return r;
}

static void finish(struct tg_pick *out, enum tg_pick_verdict v, uint64_t start_ns)
{
    out->verdict = v;
    out->elapsed_ns = tg_now_ns() - start_ns;
}

void tg_pick_process(int proc_fd, int parent_fd, const char *name, int ref_fd, const char *cg_path,
                     uint64_t budget_ns, struct tg_pick *out)
{
    uint64_t start = tg_now_ns();
    struct walk w;
    int dfd;
    int r;

    memset(out, 0, sizeof(*out));
    out->pidfd = -1;
    memset(&w, 0, sizeof(w));
    w.proc_fd = proc_fd;
    w.cg = cg_path;
    w.cglen = cg_path != NULL ? strlen(cg_path) : 0;
    w.deadline_ns = start + budget_ns;
    w.out = out;
    w.top_fd = -1;

    if (proc_fd < 0 || parent_fd < 0 || name == NULL || cg_path == NULL || w.cglen == 0) {
        out->err = EINVAL;
        finish(out, TG_PICK_INCOMPLETE, start);
        return;
    }
    do {
        dfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    } while (dfd < 0 && errno == EINTR);
    if (dfd < 0) {
        out->err = errno;
        finish(out, TG_PICK_INCOMPLETE, start);
        return;
    }

    /* 샘플링한 cgroup과 같은 인스턴스인지 확인한다(같은 이름으로 다시 만들어진 경우 방지) */
    if (ref_fd >= 0) {
        r = tg_cgroup_same(dfd, ref_fd);
        if (r != 0) {
            close(dfd);
            out->err = -r;
            finish(out, TG_PICK_INCOMPLETE, start);
            return;
        }
    }

    /* ① 운영자가 통째 종료를 원한다고 밝혀 두었다 */
    r = read_oom_group(dfd);
    if (r != 0) {
        close(dfd);
        if (r < 0)
            out->err = -r;
        finish(out, r > 0 ? TG_PICK_OOM_GROUP : TG_PICK_INCOMPLETE, start);
        return;
    }

    r = walk_dir(&w, dfd, 0);
    close(dfd);

    out->pid = w.top_pid;
    out->ppid = w.top_ppid;
    out->anon_kib = w.top_anon;

    /* 순회를 마친 시각이 예산을 넘었으면 어떤 판정도 내리지 않는다(빈 cgroup 포함) */
    if (r == WALK_OK && tg_now_ns() >= w.deadline_ns)
        r = WALK_TIMEOUT;
    if (r != WALK_OK) {
        if (w.top_fd >= 0)
            close(w.top_fd);
        finish(out, r == WALK_TIMEOUT ? TG_PICK_TIMEOUT : TG_PICK_INCOMPLETE, start);
        return;
    }
    if (w.top_fd < 0) {
        finish(out, TG_PICK_NO_PROCESS, start);
        return;
    }

    /* ③ 부모가 후보 밖이면 컨테이너의 PID 1이나 서비스의 주 프로세스다 */
    r = parent_inside(&w);
    if (tg_now_ns() >= w.deadline_ns) {
        close(w.top_fd);
        finish(out, TG_PICK_TIMEOUT, start);
        return;
    }
    if (r <= 0) {
        close(w.top_fd);
        if (r < 0)
            out->err = -r;
        finish(out, r < 0 ? TG_PICK_INCOMPLETE : TG_PICK_MAIN, start);
        return;
    }

    /* ④ 하나를 죽여 메모리가 충분히 풀려야 의미가 있다 */
    if (w.top_anon == 0 || w.top_anon * 100 < out->total_kib * TG_PICK_SHARE_PCT) {
        close(w.top_fd);
        finish(out, TG_PICK_NOT_DOMINANT, start);
        return;
    }

    /*
     * 순회 중에 프로세스가 옮겨 가고 같은 이름의 cgroup이 다시 만들어졌을 수 있다. 소속은 경로 문자열로
     * 확인했으므로, 고른 뒤 한 번 더 인스턴스를 확인한다(예전 인스턴스는 비어야 지워지므로 바뀌었으면 버린다).
     */
    if (ref_fd >= 0) {
        r = same_by_name(parent_fd, name, ref_fd);
        if (r != 0) {
            close(w.top_fd);
            out->err = -r;
            finish(out, TG_PICK_INCOMPLETE, start);
            return;
        }
    }

    /* 마지막 확인까지 마친 시각이 예산을 넘었으면 버린다. 예산 안에 끝난 판정만 쓴다 */
    if (tg_now_ns() >= w.deadline_ns) {
        close(w.top_fd);
        finish(out, TG_PICK_TIMEOUT, start);
        return;
    }

    out->pidfd = w.top_fd;
    finish(out, TG_PICK_ONE, start);
}

void tg_pick_release(struct tg_pick *p)
{
    if (p->pidfd >= 0)
        close(p->pidfd);
    p->pidfd = -1;
}

uint32_t tg_pick_share_x100(const struct tg_pick *p)
{
    if (p->total_kib == 0)
        return 0;
    return (uint32_t)(p->anon_kib * 10000 / p->total_kib);
}

const char *tg_pick_verdict_name(enum tg_pick_verdict v)
{
    switch (v) {
    case TG_PICK_ONE:
        return "one";
    case TG_PICK_OOM_GROUP:
        return "oom_group";
    case TG_PICK_INCOMPLETE:
        return "incomplete";
    case TG_PICK_TIMEOUT:
        return "timeout";
    case TG_PICK_MAIN:
        return "main";
    case TG_PICK_NOT_DOMINANT:
        return "not_dominant";
    case TG_PICK_NO_PROCESS:
        return "no_process";
    }
    return "unknown";
}
