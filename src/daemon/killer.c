/*
 * killer.c - memory.oom.group으로 묶인 cgroup의 종료 구현
 *
 * 종료 경로: 할당 금지.
 */
#include "killer.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "procfs.h"
#include "procinfo.h"
#include "protect.h"

#define CGROUP_BUF 4608
#define NAME_CAP 256

/* memory.oom.group이 1이면 1, 0이거나 파일이 없으면 0, 읽지 못하면 음수 errno */
static int oom_group(int cg_fd)
{
    char buf[16];
    size_t len = 0;
    long v = 0;
    int rc;
    int fd;

    do {
        fd = openat(cg_fd, "memory.oom.group", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    rc = tg_read_fd(fd, buf, sizeof(buf), &len);
    close(fd);
    if (rc != 0)
        return rc;
    if (!tg_parse_small_int(buf, len, &v))
        return -EINVAL;
    return v == 1 ? 1 : 0;
}

int tg_oom_group_open(int proc_fd, uint64_t pid, int cg_root_fd)
{
    char buf[CGROUP_BUF];
    const char *p;
    const char *end;
    size_t len = 0;
    int cur = -1;
    int rc = tg_proc_read(proc_fd, pid, "cgroup", buf, sizeof(buf), &len);

    if (rc != 0)
        return rc;
    if (!tg_cgroup_path(buf, len, &p, &len))
        return -EINVAL;
    end = p + len;

    /* 위에서부터 한 단계씩 내려가며 처음 만나는 묶음을 쓴다 */
    for (;;) {
        char name[NAME_CAP];
        const char *s;
        int next;

        while (p < end && *p == '/')
            p++;
        s = p;
        while (p < end && *p != '/')
            p++;
        rc = -ENOENT;
        if (p == s)
            break;
        rc = -EINVAL;
        if ((size_t)(p - s) >= sizeof(name))
            break;
        memcpy(name, s, (size_t)(p - s));
        name[p - s] = '\0';
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            break;

        do {
            next = openat(cur >= 0 ? cur : cg_root_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        } while (next < 0 && errno == EINTR);
        if (next < 0) {
            rc = -errno;
            break;
        }
        if (cur >= 0)
            close(cur);
        cur = next;
        rc = oom_group(cur);
        if (rc == 1)
            return cur;
        if (rc < 0)
            break;
    }
    if (cur >= 0)
        close(cur);
    return rc;
}

int tg_kill_cgroup(int cg_fd)
{
    ssize_t w;
    int rc = 0;
    int fd;

    do {
        fd = openat(cg_fd, "cgroup.kill", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return errno == ENOENT ? -ENOTSUP : -errno;
    do {
        w = write(fd, "1", 1);
    } while (w < 0 && errno == EINTR);
    if (w != 1)
        rc = w < 0 ? -errno : -EIO;
    close(fd);
    return rc;
}
