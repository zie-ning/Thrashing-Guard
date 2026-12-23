/*
 * targets.c - 종료 후보 cgroup 표 구현
 *
 * 스캔 스레드에서 도는 코드다. 힙 할당과 stdio를 쓰지 않는다.
 */
#include "targets.h"

#include "match.h"
#include "procfs.h"
#include "protect.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* linux_dirent64의 배치: d_ino(8) d_off(8) d_reclen(2) d_type(1) d_name[] */
#define DIRENT_RECLEN_OFF 16
#define DIRENT_NAME_OFF 19

void tg_targets_init(struct tg_targets *t)
{
    memset(t, 0, sizeof(*t));
}

const struct tg_target *tg_targets_find(const struct tg_targets *t, const char *name)
{
    if (t == NULL)
        return NULL;
    for (uint32_t i = 0; i < t->n; i++) {
        if (strcmp(t->t[i].name, name) == 0)
            return &t->t[i];
    }
    return NULL;
}

/* keep에 같은 이름, 같은 fd로 살아 있는 항목인가 */
static bool live_in(const struct tg_targets *keep, const struct tg_target *e)
{
    if (keep == NULL)
        return false;
    for (uint32_t i = 0; i < keep->n; i++) {
        if (keep->t[i].pressure_fd == e->pressure_fd && keep->t[i].current_fd == e->current_fd &&
            strcmp(keep->t[i].name, e->name) == 0)
            return true;
    }
    return false;
}

void tg_targets_release(struct tg_targets *t, const struct tg_targets *keep)
{
    for (uint32_t i = 0; i < t->n; i++) {
        struct tg_target *e = &t->t[i];

        if (live_in(keep, e))
            continue;
        if (e->pressure_fd >= 0)
            close(e->pressure_fd);
        if (e->current_fd >= 0)
            close(e->current_fd);
        e->pressure_fd = -1;
        e->current_fd = -1;
    }
    t->n = 0;
    t->skipped = 0;
    t->scanned_ns = 0;
    t->watch_gen = 0;
}

/* dfd 아래 "name/file"을 연다. */
static int open_in_dir(int dfd, const char *name, size_t nlen, const char *file)
{
    char path[TG_TARGET_NAME_CAP + 24];
    size_t flen = strlen(file);

    memcpy(path, name, nlen);
    path[nlen] = '/';
    memcpy(path + nlen + 1, file, flen + 1);
    return openat(dfd, path, O_RDONLY | O_CLOEXEC);
}

/* 1회차: 이미 표에 있던 항목만 옮긴다. 2회차: 새 항목만 더한다. */
/* 이름으로 다시 찾은 cgroup의 memory.current가 표에 보관한 fd와 같은 파일인가 */
static bool same_cgroup(int dfd, const char *name, size_t nlen, const struct tg_target *old)
{
    char path[TG_TARGET_NAME_CAP + 24];
    struct stat a;
    struct stat b;
    size_t flen = strlen("/memory.current");

    memcpy(path, name, nlen);
    memcpy(path + nlen, "/memory.current", flen + 1);
    if (fstatat(dfd, path, &a, AT_SYMLINK_NOFOLLOW) != 0)
        return false;
    if (fstat(old->current_fd, &b) != 0)
        return false;
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* memory.current를 읽는다. 읽지 못하면 false */
static bool read_current(int fd, uint64_t *bytes)
{
    char buf[32];
    size_t len = 0;

    return tg_read_fd(fd, buf, sizeof(buf), &len) == 0 && tg_parse_u64(buf, len, bytes) == 0;
}

/*
 * 가득 찬 표에서 뺄 항목을 고른다: cur에서 옮겨 온 것 중 min_bytes 미만이면서 가장 작은 것. 없으면 -1.
 * 이번에 새로 연 항목은 빼지 않는다(cur에 없어 fd를 닫을 곳이 없어진다).
 */
static int find_small(const struct tg_targets *next, const struct tg_targets *cur)
{
    uint64_t least = next->min_bytes;
    int found = -1;

    for (uint32_t i = 0; i < next->n; i++) {
        uint64_t bytes = 0;

        if (!live_in(cur, &next->t[i]))
            continue;
        if (!read_current(next->t[i].current_fd, &bytes))
            bytes = 0; /* 읽지 못하는 항목(사라지는 중)은 먼저 뺀다 */
        if (bytes < least) {
            least = bytes;
            found = (int)i;
        }
    }
    return found;
}

static void add_entry(struct tg_targets *next, const struct tg_targets *cur, int dfd,
                      const char *name, size_t nlen, uint64_t now_ns, bool second)
{
    const struct tg_target *old;
    struct tg_target *e;
    uint64_t bytes = 0;
    int slot = -1;
    int pfd;
    int sfd;

    if (nlen == 0 || nlen >= TG_TARGET_NAME_CAP)
        return;
    if (name[0] == '.' && (nlen == 1 || (nlen == 2 && name[1] == '.')))
        return;
    if (!tg_match_name(next->match, name))
        return; /* 종료 후보로 삼을 이름이 아니다 */

    old = tg_targets_find(cur, name);
    if (old != NULL && !same_cgroup(dfd, name, nlen, old)) {
        /* 같은 이름으로 다시 만들어진 cgroup이다. 옛 fd와 발견 시각을 버리고 새 항목으로 다룬다 */
        old = NULL;
    }
    if (old != NULL) {
        if (second)
            return;
        if (next->n >= TG_MAX_TARGETS) {
            next->skipped++;
            return;
        }
        next->t[next->n++] = *old;
        return;
    }
    if (!second)
        return;

    sfd = open_in_dir(dfd, name, nlen, "memory.current");
    if (sfd < 0)
        return; /* 디렉터리가 아니거나 memory 컨트롤러가 없다 */
    /* 종료 자격에 못 미치는 크기는 담지 않는다. 커지면 다음 스캔에서 담는다 */
    if (next->min_bytes > 0 && (!read_current(sfd, &bytes) || bytes < next->min_bytes)) {
        close(sfd);
        return;
    }
    pfd = open_in_dir(dfd, name, nlen, "memory.pressure");
    if (pfd < 0) {
        close(sfd);
        return;
    }
    if (next->n >= TG_MAX_TARGETS) {
        slot = find_small(next, cur);
        if (slot < 0) {
            close(pfd);
            close(sfd);
            next->skipped++;
            return;
        }
    }

    /* 빼는 항목의 fd는 cur가 들고 있으므로 여기서 닫지 않는다 */
    e = slot >= 0 ? &next->t[slot] : &next->t[next->n++];
    memcpy(e->name, name, nlen);
    e->name[nlen] = '\0';
    e->pressure_fd = pfd;
    e->current_fd = sfd;
    e->first_seen_ns = now_ns;
    e->protect = TG_PROTECT_UNKNOWN; /* tg_targets_mark가 확인하기 전에는 보호로 다룬다 */
}

/* 디렉터리를 한 번 훑는다. */
static int scan_pass(struct tg_targets *next, const struct tg_targets *cur, int dfd,
                     uint64_t now_ns, bool second)
{
    char buf[4096];
    int rc = 0;
    bool done = false;

    if (lseek(dfd, 0, SEEK_SET) < 0)
        return -errno;

    while (!done) {
        long n = syscall(SYS_getdents64, dfd, buf, sizeof(buf));
        long off = 0;

        if (n < 0) {
            if (errno == EINTR)
                continue;
            rc = -errno;
            break;
        }
        if (n == 0)
            break;

        while (off < n) {
            uint16_t reclen;

            if (n - off < DIRENT_NAME_OFF + 1) {
                rc = -EIO;
                done = true;
                break;
            }
            memcpy(&reclen, buf + off + DIRENT_RECLEN_OFF, sizeof(reclen));
            if (reclen < DIRENT_NAME_OFF + 1 || reclen > n - off) {
                rc = -EIO;
                done = true;
                break;
            }
            add_entry(next, cur, dfd, buf + off + DIRENT_NAME_OFF,
                      strnlen(buf + off + DIRENT_NAME_OFF, (size_t)reclen - DIRENT_NAME_OFF),
                      now_ns, second);
            off += reclen;
        }
    }
    return rc;
}

/*
 * 표가 가득 차도 기존 항목이 밀려나지 않도록 두 번 훑는다.
 * 1회차에 기존 항목을 먼저 옮기고, 2회차에 새 항목을 남는 자리에 더한다.
 */
int tg_targets_rebuild(struct tg_targets *next, const struct tg_targets *cur, const char *parent,
                       uint64_t now_ns)
{
    int dfd;
    int rc;

    tg_targets_release(next, cur);

    dfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return -errno;

    rc = scan_pass(next, cur, dfd, now_ns, false);
    if (rc == 0)
        rc = scan_pass(next, cur, dfd, now_ns, true);
    close(dfd);

    if (rc != 0)
        tg_targets_release(next, cur);
    return rc;
}
