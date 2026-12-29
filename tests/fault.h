/*
 * fault.h - 시스템 호출 실패 주입
 *
 * 링커의 --wrap으로 데몬 코드의 pread, openat, fstatat와 tg_pidfd_signal을 가로채, 고른 대상에서만 실패하게 한다.
 * 테스트 프로그램에만 들어간다(Makefile의 TEST_LDFLAGS). 한 프로그램에서 한 번만 포함한다.
 * 스캔 스레드도 이 함수들을 부르므로 상태는 원자 변수로 둔다.
 */
#ifndef TG_FAULT_H
#define TG_FAULT_H

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

enum fault_call { FAULT_NONE, FAULT_PREAD, FAULT_OPENAT, FAULT_FSTATAT, FAULT_SIGNAL };

static atomic_int fault_call;
static atomic_int fault_fd = -1;             /* FAULT_PREAD: 이 fd만 실패한다 */
static const char *_Atomic fault_path; /* FAULT_OPENAT, FAULT_FSTATAT: 이 상대 경로만 실패한다 */
static atomic_int fault_err;

/*
 * call이 대상(fd 또는 path)에서 err로 실패하게 한다. fault_off를 부를 때까지 이어진다.
 * FAULT_SIGNAL은 대상을 가리지 않는다. 프로세스 하나를 종료하는 신호가 모두 실패한다.
 */
static void fault_on(enum fault_call call, int fd, const char *path, int err)
{
    atomic_store(&fault_call, FAULT_NONE);
    atomic_store(&fault_fd, fd);
    atomic_store(&fault_path, path);
    atomic_store(&fault_err, err);
    atomic_store(&fault_call, (int)call);
}

static void fault_off(void)
{
    atomic_store(&fault_call, FAULT_NONE);
}

static int fault_hit_path(enum fault_call call, const char *path)
{
    const char *want;

    if (atomic_load(&fault_call) != (int)call)
        return 0;
    want = atomic_load(&fault_path);
    if (want == NULL || strcmp(want, path) != 0)
        return 0;
    errno = atomic_load(&fault_err);
    return 1;
}

ssize_t __real_pread(int fd, void *buf, size_t n, off_t off);
ssize_t __wrap_pread(int fd, void *buf, size_t n, off_t off);
int __real_openat(int dfd, const char *path, int flags, ...);
int __wrap_openat(int dfd, const char *path, int flags, ...);
int __real_fstatat(int dfd, const char *path, struct stat *st, int flags);
int __wrap_fstatat(int dfd, const char *path, struct stat *st, int flags);
int __real_tg_pidfd_signal(int pidfd, int sig);
int __wrap_tg_pidfd_signal(int pidfd, int sig);

ssize_t __wrap_pread(int fd, void *buf, size_t n, off_t off)
{
    if (atomic_load(&fault_call) == FAULT_PREAD && fd == atomic_load(&fault_fd)) {
        errno = atomic_load(&fault_err);
        return -1;
    }
    return __real_pread(fd, buf, n, off);
}

/* 데몬은 openat으로 파일을 만들지 않으므로 mode 인자는 넘기지 않는다 */
int __wrap_openat(int dfd, const char *path, int flags, ...)
{
    return fault_hit_path(FAULT_OPENAT, path) ? -1 : __real_openat(dfd, path, flags);
}

int __wrap_fstatat(int dfd, const char *path, struct stat *st, int flags)
{
    return fault_hit_path(FAULT_FSTATAT, path) ? -1 : __real_fstatat(dfd, path, st, flags);
}

int __wrap_tg_pidfd_signal(int pidfd, int sig)
{
    if (atomic_load(&fault_call) == FAULT_SIGNAL)
        return -atomic_load(&fault_err);
    return __real_tg_pidfd_signal(pidfd, sig);
}

#endif /* TG_FAULT_H */
