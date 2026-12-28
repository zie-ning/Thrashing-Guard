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
        if (keep->t[i].current_fd == e->current_fd && strcmp(keep->t[i].name, e->name) == 0)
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
        if (e->current_fd >= 0)
            close(e->current_fd);
        e->current_fd = -1;
    }
    t->n = 0;
    t->skipped = 0;
    t->unopened = 0;
    t->incomplete_ns = 0;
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

/* 대상이 없다는 뜻의 오류인가(폴더가 아님, memory 컨트롤러가 없음, 지워짐). 그 밖은 일시적일 수 있다 */
static bool gone_err(int err)
{
    return err == ENOENT || err == ENOTDIR || err == ENODEV;
}

/*
 * 이름으로 다시 찾은 cgroup의 memory.current가 표에 보관한 fd와 같은 파일인가. 확인하지 못했으면(사라진
 * 것과 다른 오류) 같다고 본다. 다르다고 보면 유예가 처음부터 다시 시작되어 원인의 종료가 밀린다. 다른
 * cgroup이었더라도 종료 직전에 다시 확인하므로(tg_kill_cgroup_checked) 잘못 종료하지 않는다.
 */
static bool same_cgroup(int dfd, const char *name, size_t nlen, const struct tg_target *old)
{
    char path[TG_TARGET_NAME_CAP + 24];
    struct stat a;
    struct stat b;
    size_t flen = strlen("/memory.current");

    memcpy(path, name, nlen);
    memcpy(path + nlen, "/memory.current", flen + 1);
    if (fstatat(dfd, path, &a, AT_SYMLINK_NOFOLLOW) != 0)
        return !gone_err(errno);
    if (fstat(old->current_fd, &b) != 0)
        return false;
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* memory.current를 읽는다. 성공하면 0, 실패하면 음수 errno */
static int read_current(int fd, uint64_t *bytes)
{
    char buf[32];
    size_t len = 0;
    int rc = tg_read_fd(fd, buf, sizeof(buf), &len);

    return rc != 0 ? rc : tg_parse_u64(buf, len, bytes);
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
        int rc;

        if (!live_in(cur, &next->t[i]))
            continue;
        rc = read_current(next->t[i].current_fd, &bytes);
        if (rc == -ENODEV)
            bytes = 0; /* 사라지는 중인 항목은 먼저 뺀다 */
        else if (rc != 0)
            continue; /* 크기를 모르는 항목은 빼지 않는다. 원인일 수 있다 */
        if (bytes < least) {
            least = bytes;
            found = (int)i;
        }
    }
    return found;
}

/* 폴더에서 찾은 이름 하나를 검사해, 아직 next에 없는 후보면 담는다. */
static void add_entry(struct tg_targets *next, const struct tg_targets *cur, int dfd,
                      const char *name, size_t nlen, uint64_t now_ns)
{
    struct tg_target *e;
    uint64_t bytes = 0;
    int slot = -1;
    int fd;

    if (nlen == 0 || nlen >= TG_TARGET_NAME_CAP)
        return;
    if (name[0] == '.' && (nlen == 1 || (nlen == 2 && name[1] == '.')))
        return;
    if (!tg_match_name(next->match, name))
        return; /* 종료 후보로 삼을 이름이 아니다 */
    if (tg_targets_find(next, name) != NULL)
        return; /* 직전 표에서 옮겨 온 후보다 */

    fd = open_in_dir(dfd, name, nlen, "memory.current");
    if (fd < 0) {
        if (!gone_err(errno))
            next->unopened++;
        return;
    }
    /* 종료 자격에 못 미치는 크기는 담지 않는다. 커지면 다음 스캔에서 담는다 */
    if (next->min_bytes > 0) {
        int rc = read_current(fd, &bytes);

        if (rc != 0 && rc != -ENODEV)
            next->unopened++;
        if (rc != 0 || bytes < next->min_bytes) {
            close(fd);
            return;
        }
    }
    if (next->n >= TG_MAX_TARGETS) {
        slot = find_small(next, cur);
        if (slot < 0) {
            close(fd);
            next->skipped++;
            return;
        }
    }

    /* 빼는 항목의 fd는 cur가 들고 있으므로 여기서 닫지 않는다 */
    e = slot >= 0 ? &next->t[slot] : &next->t[next->n++];
    memcpy(e->name, name, nlen);
    e->name[nlen] = '\0';
    e->current_fd = fd;
    e->first_seen_ns = now_ns;
    e->protect = TG_PROTECT_UNKNOWN; /* tg_targets_mark가 확인하기 전에는 보호로 다룬다 */
}

/* 디렉터리를 한 번 훑는다. */
static int scan_pass(struct tg_targets *next, const struct tg_targets *cur, int dfd,
                     uint64_t now_ns)
{
    char buf[4096];
    int rc = 0;
    bool done = false;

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
                      now_ns);
            off += reclen;
        }
    }
    return rc;
}

/*
 * 직전 표의 항목은 이름을 알고 있으므로 폴더를 훑지 않고 바로 확인해 먼저 옮긴다. 그래서 새 항목이
 * 먼저 자리를 차지해 기존 항목이 밀려나는 일이 없다. 폴더는 새 항목을 찾느라 한 번만 훑는다.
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

    for (uint32_t i = 0; cur != NULL && i < cur->n; i++) {
        const struct tg_target *old = &cur->t[i];

        /* 사라졌거나 같은 이름으로 다시 만들어진 것은 옮기지 않는다. 후자는 아래에서 새 항목이 된다 */
        if (same_cgroup(dfd, old->name, strlen(old->name), old))
            next->t[next->n++] = *old;
    }

    rc = scan_pass(next, cur, dfd, now_ns);
    close(dfd);

    if (rc != 0)
        tg_targets_release(next, cur);
    return rc;
}
