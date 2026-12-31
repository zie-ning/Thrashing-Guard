/*
 * envcheck.c - 시작 시 실행 환경 점검
 */
#include "envcheck.h"

#include <fcntl.h>
#include <sys/statfs.h>
#include <unistd.h>

#include "procinfo.h"
#include "protect.h"

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

static void add(struct tg_env_report *r, const char *msg)
{
    if (r->n < TG_ENV_MAX_ISSUES)
        r->issue[r->n++] = msg;
}

static bool own_cgroup_readable(const char *proc_path)
{
    char buf[4608];
    const char *path;
    size_t len = 0;
    size_t plen = 0;
    int fd = open(proc_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int rc;

    if (fd < 0)
        return false;
    rc = tg_proc_read(fd, (uint64_t)getpid(), "cgroup", buf, sizeof(buf), &len);
    close(fd);
    return rc == 0 && tg_cgroup_path(buf, len, &path, &plen);
}

void tg_env_check(const char *cgroup_root, const char *proc_path, struct tg_env_report *r)
{
    struct statfs sf;
    int fd;

    r->n = 0;
    if (statfs(cgroup_root, &sf) != 0 || (unsigned long)sf.f_type != (unsigned long)CGROUP2_SUPER_MAGIC)
        add(r, "cgroup v2 is not mounted at /sys/fs/cgroup, protected services cannot be identified");
    if (!own_cgroup_readable(proc_path))
        add(r, "cannot read cgroup v2 membership from /proc/<pid>/cgroup, protected services cannot be identified");

    fd = tg_pidfd_open((uint64_t)getpid());
    if (fd < 0 || tg_pidfd_signal(fd, 0) != 0)
        add(r, "pidfd is unavailable (needs Linux 5.3 or later), termination will fail");
    if (fd >= 0)
        close(fd);
}
