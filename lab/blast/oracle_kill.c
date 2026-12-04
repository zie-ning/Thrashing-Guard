/*
 * 피해 범위 실험의 비교군 "원인 워커만 종료"를 흉내 내는 VM 안 감시기.
 *
 * 데몬은 dry-run으로 돌며 종료 결정을 로그 파일(tmpfs)에 `judge kill`로 남긴다. 이 감시기는 그 줄이
 * 나타나는 즉시 하네스가 미리 알려 준 원인 워커 PID 하나에만 SIGKILL을 보낸다. 즉 "데몬이 원인을
 * 완벽하게 골라 프로세스 하나만 죽였다면"의 결과를 만든다(이득의 상한).
 *
 * 스래싱 중에도 늦지 않도록 메모리를 고정(mlockall)하고, 로그와 PID 파일은 tmpfs에 둔다.
 *
 * 사용법: oracle_kill <데몬 로그 경로> <PID 파일> <결과 파일>
 *   PID 파일   하네스가 원인 워커의 호스트 PID를 써 넣는다. 생길 때까지 기다린다
 *   결과 파일   종료한 뒤 한 줄을 쓴다: kill_unix_ns=<시각> pid=<PID> rc=<0 또는 -errno>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define POLL_NS 20000000L /* 20 ms */
#define NEEDLE "judge kill"

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void nap(void)
{
    struct timespec ts = {0, POLL_NS};

    nanosleep(&ts, NULL);
}

static int read_pid(const char *path)
{
    char buf[32];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    return atoi(buf);
}

int main(int argc, char **argv)
{
    /* 경계에 걸친 NEEDLE을 놓치지 않도록 앞 읽기의 끝부분을 남겨 이어 붙인다 */
    char buf[4096 + sizeof(NEEDLE)];
    size_t keep = 0;
    off_t off = 0;
    int pid = 0, fd = -1, rc;
    FILE *out;

    if (argc != 4) {
        fprintf(stderr, "사용법: %s <데몬 로그> <PID 파일> <결과 파일>\n", argv[0]);
        return 2;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        perror("mlockall");

    for (;;) {
        ssize_t n;

        if (pid <= 0)
            pid = read_pid(argv[2]);
        if (fd < 0)
            fd = open(argv[1], O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            while ((n = pread(fd, buf + keep, sizeof(buf) - keep - 1, off)) > 0) {
                size_t total = keep + (size_t)n;
                size_t tail = strlen(NEEDLE) - 1;

                off += n;
                buf[total] = '\0';
                if (strstr(buf, NEEDLE) != NULL)
                    goto found;
                keep = total < tail ? total : tail;
                memmove(buf, buf + total - keep, keep);
            }
        }
        nap();
    }

found:
    /* 결정이 PID보다 먼저 나왔으면 PID가 생길 때까지 기다린다(실험 설계상 일어나지 않아야 한다) */
    while ((pid = read_pid(argv[2])) <= 0)
        nap();
    rc = kill(pid, SIGKILL) == 0 ? 0 : -errno;
    {
        long long t = now_ns();

        out = fopen(argv[3], "w");
        if (out == NULL)
            return 1;
        fprintf(out, "kill_unix_ns=%lld pid=%d rc=%d\n", t, pid, rc);
        fclose(out);
    }
    return rc == 0 ? 0 : 1;
}
