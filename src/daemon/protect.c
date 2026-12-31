/*
 * protect.c - 종료하지 않을 프로세스 판정 구현
 *
 * 핵심 경로: 할당 금지.
 */
#include "protect.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "match.h"
#include "mono.h"
#include "procinfo.h"

/* linux_dirent64의 배치: d_ino(8) d_off(8) d_reclen(2) d_type(1) d_name[] */
#define DIRENT_RECLEN_OFF 16
#define DIRENT_TYPE_OFF 18
#define DIRENT_NAME_OFF 19

#define OOM_ADJ_PROTECTED (-1000)
#define CGROUP_BUF 4608 /* 경로 최대 길이(4096)와 v1이 섞인 줄 몇 개 */
#define NAME_CAP 256    /* cgroup 이름 하나의 최대 길이 + NUL */

/* 경로의 다음 요소를 name에 복사한다. 더 없거나 너무 길면 false. */
static bool next_name(const char **p, const char *end, char name[NAME_CAP])
{
    const char *s = *p;
    const char *e;

    while (s < end && *s == '/')
        s++;
    e = s;
    while (e < end && *e != '/')
        e++;
    *p = e;
    if (e == s || (size_t)(e - s) >= NAME_CAP)
        return false;
    memcpy(name, s, (size_t)(e - s));
    name[e - s] = '\0';
    return true;
}

static bool is_slice(const char *name)
{
    size_t n = strlen(name);

    return n > 6 && strcmp(name + n - 6, ".slice") == 0;
}

static void put_unit(char *unit, size_t cap, const char *name)
{
    size_t n = strnlen(name, cap - 1);

    memcpy(unit, name, n);
    unit[n] = '\0';
    /* 로그 한 줄의 칸을 나누는 공백과 줄바꿈이 이름에 있으면 바꾼다 */
    for (size_t i = 0; i < n; i++) {
        if (unit[i] <= ' ' || unit[i] == 0x7f)
            unit[i] = '_';
    }
}

bool tg_protect_path(const char *path, size_t len, const char *match, char *unit, size_t unit_cap)
{
    const char *end = path + len;
    char name[NAME_CAP];
    bool in_system = false;
    bool first = true;

    if (unit != NULL)
        put_unit(unit, unit_cap, "-");
    for (;;) {
        if (!next_name(&path, end, name))
            return false;
        if (!is_slice(name))
            break;
        if (first)
            in_system = strcmp(name, "system.slice") == 0;
        first = false;
    }
    if (unit != NULL)
        put_unit(unit, unit_cap, name);

    if (in_system && tg_match_name(TG_PROTECT_BUILTIN, name))
        return true;
    return tg_match_name(match, name);
}

bool tg_cgroup_path(const char *buf, size_t len, const char **path, size_t *plen)
{
    const char *p = buf;
    const char *end = buf + len;

    while (p < end) {
        const char *le = memchr(p, '\n', (size_t)(end - p));

        if (le == NULL)
            le = end;
        if (le - p > 3 && memcmp(p, "0::", 3) == 0 && p[3] == '/') {
            *path = p + 3;
            *plen = (size_t)(le - p) - 3;
            return true;
        }
        p = le < end ? le + 1 : end;
    }
    return false;
}

/* 이름은 파일에 적힌 그대로 비교한다. 후보 표의 comm은 로그용으로 글자를 바꾼 것이라 쓰지 않는다 */
static enum tg_protect_state protect_by_name(int proc_fd, uint64_t pid, const char *names)
{
    char buf[64]; /* 이름은 최대 15바이트와 개행이다 */
    size_t len = 0;
    int rc;

    if (names[0] == '\0')
        return TG_PROTECT_NO;
    rc = tg_proc_read(proc_fd, pid, "comm", buf, sizeof(buf), &len);
    if (rc != 0)
        return tg_proc_gone(rc) ? TG_PROTECT_GONE : TG_PROTECT_UNKNOWN;
    if (len == 0 || buf[len - 1] != '\n')
        return TG_PROTECT_UNKNOWN;
    buf[len - 1] = '\0';
    return tg_match_name(names, buf) ? TG_PROTECT_YES : TG_PROTECT_NO;
}

enum tg_protect_state tg_protect_process(int proc_fd, uint64_t pid, const struct tg_protect_extra *extra,
                                         char *unit, size_t unit_cap)
{
    char buf[CGROUP_BUF];
    const char *path;
    size_t plen = 0;
    size_t len = 0;
    long adj = 0;
    int rc;

    if (unit != NULL)
        put_unit(unit, unit_cap, "-");
    if (pid == 1 || pid == (uint64_t)getpid())
        return TG_PROTECT_YES;

    rc = tg_proc_read(proc_fd, pid, "cgroup", buf, sizeof(buf), &len);
    if (rc != 0)
        return tg_proc_gone(rc) ? TG_PROTECT_GONE : TG_PROTECT_UNKNOWN;
    if (!tg_cgroup_path(buf, len, &path, &plen))
        return TG_PROTECT_UNKNOWN;
    if (tg_protect_path(path, plen, extra->match, unit, unit_cap))
        return TG_PROTECT_YES;

    rc = tg_proc_read(proc_fd, pid, "oom_score_adj", buf, sizeof(buf), &len);
    if (rc != 0)
        return tg_proc_gone(rc) ? TG_PROTECT_GONE : TG_PROTECT_UNKNOWN;
    if (!tg_parse_small_int(buf, len, &adj))
        return TG_PROTECT_UNKNOWN;
    if (adj == OOM_ADJ_PROTECTED)
        return TG_PROTECT_YES;
    return protect_by_name(proc_fd, pid, extra->name);
}

/* ---------- 묶음 확인 ---------- */

struct walk {
    int proc_fd;
    uint64_t want_pid;
    const struct tg_protect_extra *extra;
    uint64_t deadline_ns;
    bool saw_want;
};

static enum tg_protect_state walk_pid(struct walk *w, uint64_t pid)
{
    enum tg_protect_state r;

    if (tg_now_ns() >= w->deadline_ns)
        return TG_PROTECT_UNKNOWN;
    if (pid == w->want_pid)
        w->saw_want = true;
    r = tg_protect_process(w->proc_fd, pid, w->extra, NULL, 0);
    return r == TG_PROTECT_GONE ? TG_PROTECT_NO : r;
}

/* cgroup.procs를 조각으로 읽으며 프로세스마다 확인한다. 목록을 모으지 않으므로 수에 상한이 없다. */
static enum tg_protect_state walk_procs(struct walk *w, int dfd)
{
    char buf[1024];
    uint64_t pid = 0;
    bool in_num = false;
    enum tg_protect_state r = TG_PROTECT_NO;
    int fd;

    do {
        fd = openat(dfd, "cgroup.procs", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return TG_PROTECT_UNKNOWN;

    while (r == TG_PROTECT_NO) {
        ssize_t n = read(fd, buf, sizeof(buf));

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            r = TG_PROTECT_UNKNOWN;
        if (n <= 0)
            break;
        for (ssize_t i = 0; i < n && r == TG_PROTECT_NO; i++) {
            if (buf[i] >= '0' && buf[i] <= '9' && pid <= INT32_MAX) {
                pid = pid * 10 + (uint64_t)(buf[i] - '0');
                in_num = true;
            } else if (buf[i] == '\n' && in_num) {
                r = walk_pid(w, pid);
                pid = 0;
                in_num = false;
            } else {
                r = TG_PROTECT_UNKNOWN; /* 예상하지 못한 형식 */
            }
        }
    }
    close(fd);
    if (r == TG_PROTECT_NO && in_num)
        r = walk_pid(w, pid);
    return r;
}

static enum tg_protect_state walk_dir(struct walk *w, int dfd, int depth)
{
    char buf[2048];
    enum tg_protect_state r = walk_procs(w, dfd);

    while (r == TG_PROTECT_NO) {
        long n = syscall(SYS_getdents64, dfd, buf, sizeof(buf));

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return TG_PROTECT_UNKNOWN;
        if (n == 0)
            break;

        for (long off = 0; off < n && r == TG_PROTECT_NO;) {
            uint16_t reclen;
            unsigned char type;
            const char *name;
            int sub;

            if (tg_now_ns() >= w->deadline_ns)
                return TG_PROTECT_UNKNOWN; /* 빈 하위 cgroup이 많아도 시간 제한을 지킨다 */
            if (n - off < DIRENT_NAME_OFF + 1)
                return TG_PROTECT_UNKNOWN;
            memcpy(&reclen, buf + off + DIRENT_RECLEN_OFF, sizeof(reclen));
            if (reclen < DIRENT_NAME_OFF + 1 || reclen > n - off)
                return TG_PROTECT_UNKNOWN;
            type = (unsigned char)buf[off + DIRENT_TYPE_OFF];
            name = buf + off + DIRENT_NAME_OFF;
            off += reclen;

            if (type != DT_DIR && type != DT_UNKNOWN)
                continue;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                continue;
            if (depth >= TG_PROTECT_MAX_DEPTH)
                return TG_PROTECT_UNKNOWN; /* 상한 아래에 하위 cgroup이 더 있다 */
            do {
                sub = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            } while (sub < 0 && errno == EINTR);
            if (sub < 0) {
                if (errno == ENOTDIR || errno == ENOENT)
                    continue; /* 폴더가 아니거나 그 사이 사라졌다 */
                return TG_PROTECT_UNKNOWN;
            }
            r = walk_dir(w, sub, depth + 1);
            close(sub);
        }
    }
    return r;
}

enum tg_protect_state tg_protect_cgroup(int proc_fd, int cg_fd, uint64_t want_pid,
                                        const struct tg_protect_extra *extra, uint64_t deadline_ns)
{
    struct walk w = {.proc_fd = proc_fd, .want_pid = want_pid, .extra = extra, .deadline_ns = deadline_ns};
    enum tg_protect_state r = walk_dir(&w, cg_fd, 0);

    return r == TG_PROTECT_NO && !w.saw_want ? TG_PROTECT_UNKNOWN : r;
}
