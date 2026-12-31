/*
 * procinfo.c - /proc/<pid> 읽기와 pidfd 구현
 *
 * 핵심 경로: 할당 금지.
 */
#include "procinfo.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "procfs.h"

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

#define PID_DIGITS_MAX 10
#define KIB_MAX (UINT64_MAX / 4096) /* 뒤에서 바이트와 백분율을 계산해도 넘치지 않는 값 */

bool tg_parse_pid(const char *name, uint64_t *pid)
{
    uint64_t v = 0;
    size_t n = 0;

    for (; name[n] >= '0' && name[n] <= '9'; n++) {
        if (n >= PID_DIGITS_MAX)
            return false;
        v = v * 10 + (uint64_t)(name[n] - '0');
    }
    if (n == 0 || name[n] != '\0' || v == 0 || v > INT32_MAX)
        return false;
    *pid = v;
    return true;
}

bool tg_proc_gone(int rc)
{
    return rc == -ENOENT || rc == -ESRCH;
}

/* "<pid>/<file>"을 만든다. 넘치면 false. */
static bool proc_path(char *out, size_t cap, uint64_t pid, const char *file)
{
    char digits[20];
    size_t nd = 0;
    size_t n = 0;
    size_t fl = strlen(file);

    do {
        digits[nd++] = (char)('0' + pid % 10);
        pid /= 10;
    } while (pid > 0 && nd < sizeof(digits));
    /* 반복문이 이미 막지만, 정적 분석기가 배열 경계를 알도록 한 번 더 자른다 */
    if (nd > sizeof(digits))
        nd = sizeof(digits);
    if (nd + 1 + fl + 1 > cap)
        return false;
    for (size_t i = nd; i > 0; i--)
        out[n++] = digits[i - 1];
    out[n++] = '/';
    memcpy(out + n, file, fl + 1);
    return true;
}

int tg_proc_open(int proc_fd, uint64_t pid, const char *file)
{
    char path[48];
    int fd;

    if (!proc_path(path, sizeof(path), pid, file))
        return -ENAMETOOLONG;
    do {
        fd = openat(proc_fd, path, O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    return fd < 0 ? -errno : fd;
}

int tg_proc_read(int proc_fd, uint64_t pid, const char *file, char *buf, size_t cap, size_t *len)
{
    int fd = tg_proc_open(proc_fd, pid, file);
    int rc;

    if (fd < 0)
        return fd;
    rc = tg_read_fd(fd, buf, cap, len);
    close(fd);
    return rc;
}

/* 줄 머리가 key인 줄의 나머지를 [*s, *e)로 돌려준다. */
static bool status_line(const char *buf, size_t len, const char *key, const char **s, const char **e)
{
    size_t kl = strlen(key);
    const char *p = buf;
    const char *end = buf + len;

    while (p < end) {
        const char *le = memchr(p, '\n', (size_t)(end - p));

        if (le == NULL)
            le = end;
        if ((size_t)(le - p) > kl && memcmp(p, key, kl) == 0) {
            p += kl;
            while (p < le && (*p == ' ' || *p == '\t'))
                p++;
            *s = p;
            *e = le;
            return true;
        }
        p = le < end ? le + 1 : end;
    }
    return false;
}

bool tg_status_anon(const char *buf, size_t len, uint64_t *kib)
{
    const char *p;
    const char *e;
    uint64_t v = 0;
    bool any = false;

    if (!status_line(buf, len, "RssAnon:", &p, &e))
        return false;
    for (; p < e && *p >= '0' && *p <= '9'; p++) {
        v = v * 10 + (uint64_t)(*p - '0');
        any = true;
        if (v > KIB_MAX)
            return false;
    }
    if (!any)
        return false;
    *kib = v;
    return true;
}

void tg_status_comm(const char *buf, size_t len, char *out, size_t cap)
{
    const char *p;
    const char *e;
    size_t n = 0;

    if (status_line(buf, len, "Name:", &p, &e)) {
        for (; p < e && n + 1 < cap; p++) {
            char c = *p;
            bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c != '\0' && strchr("._-/:@+", c) != NULL);

            out[n++] = ok ? c : '_';
        }
    }
    if (n == 0 && cap > 1)
        out[n++] = '-';
    out[n] = '\0';
}

bool tg_parse_small_int(const char *buf, size_t len, long *out)
{
    size_t i = 0;
    bool neg = false;
    bool any = false;
    long v = 0;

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
        if (buf[i] != '\n' && buf[i] != ' ')
            return false;
    }
    *out = neg ? -v : v;
    return true;
}

int tg_pidfd_open(uint64_t pid)
{
    long fd = syscall(SYS_pidfd_open, (pid_t)pid, 0);

    return fd < 0 ? -errno : (int)fd;
}

int tg_pidfd_signal(int pidfd, int sig)
{
    return syscall(SYS_pidfd_send_signal, pidfd, sig, NULL, 0) != 0 ? -errno : 0;
}
