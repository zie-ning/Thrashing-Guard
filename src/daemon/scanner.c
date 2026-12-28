/*
 * scanner.c - 스캔 스레드 구현
 *
 * 스레드 본문은 할당을 하지 않는다(targets.c가 getdents64와 스택 버퍼만 쓴다).
 */
#include "scanner.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "mono.h"
#include "protect.h"

/* 메인이 표를 잡고 있어 건너뛰었을 때 다시 시도할 간격. 메인은 틱 하나를 처리하는 동안만 잡는다. */
#define BUSY_RETRY_NS (20ull * 1000000ull)

static void wake(const struct tg_scanner *s)
{
    uint64_t one = 1;
    ssize_t n;

    do {
        n = write(s->wake_fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    /* EAGAIN은 카운터가 가득 찬 것이고, 그러면 어차피 깨어난다 */
}

/* 새 표를 만들어 공개한다. 실패하면 지금 표를 그대로 둔다. */
static void scan_once(struct tg_scanner *s, int cur)
{
    int nxt = 1 - cur;
    uint64_t start = tg_now_ns();
    unsigned gen = atomic_load(&s->watch_gen); /* 훑기 전에 읽는다. 도중에 시작된 관찰의 것으로 치지 않게 */
    uint64_t us;
    int rc;

    s->tbl[nxt].min_bytes = atomic_load(&s->min_bytes);
    rc = tg_targets_rebuild(&s->tbl[nxt], &s->tbl[cur], s->parent, start);
    if (rc == 0)
        rc = tg_targets_mark(&s->tbl[nxt], s->proc_fd, s->parent);

    us = (tg_now_ns() - start) / 1000ull;
    if (us > UINT_MAX)
        us = UINT_MAX;
    if (us > atomic_load(&s->max_scan_us))
        atomic_store(&s->max_scan_us, (unsigned)us); /* 쓰는 쪽은 이 스레드뿐이다 */

    if (rc == 0) {
        s->tbl[nxt].watch_gen = gen;
        if (s->tbl[nxt].unopened > 0) {
            /* 이번 관찰의 직전 스캔도 그랬으면 처음 시각을 이어받는다. 매번 새로 세면 끝없이 기다리게 된다 */
            bool same = s->tbl[cur].incomplete_ns != 0 && s->tbl[cur].watch_gen == gen;

            s->tbl[nxt].incomplete_ns = same ? s->tbl[cur].incomplete_ns : start;
            atomic_fetch_add(&s->open_errors, s->tbl[nxt].unopened);
        }
        atomic_store(&s->current, nxt);
        atomic_fetch_add(&s->scans, 1);
    } else {
        atomic_fetch_add(&s->scan_errors, 1);
    }
}

/* 메인이 깨우거나 timeout_ns가 지날 때까지 잔다. 깨웠으면 true. */
static bool wait_wake(const struct tg_scanner *s, bool forever, uint64_t timeout_ns)
{
    struct pollfd p = {.fd = s->wake_fd, .events = POLLIN, .revents = 0};
    uint64_t ms = (timeout_ns + 999999ull) / 1000000ull;
    int timeout = forever ? -1 : (ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms);
    uint64_t v;

    if (poll(&p, 1, timeout) <= 0 || (p.revents & POLLIN) == 0)
        return false;
    return read(s->wake_fd, &v, sizeof(v)) == (ssize_t)sizeof(v);
}

static void *scan_main(void *arg)
{
    struct tg_scanner *s = arg;
    uint64_t interval_ns = (uint64_t)s->interval_ms * 1000000ull;
    /* 이 시각 전에는 (관찰 시작이 아니면) 스캔하지 않는다. 0으로 두면 켜자마자 시작한 관찰에서 두 번 스캔한다 */
    uint64_t next_ns = tg_now_ns() + interval_ns;
    uint64_t busy_until = 0;
    bool kick = false; /* 관찰이 막 시작됐다. 간격을 기다리지 않는다 */

    while (!atomic_load(&s->stop)) {
        uint64_t now;
        uint64_t due;
        int cur;

        if (!atomic_load(&s->watching)) {
            kick = wait_wake(s, true, 0);
            continue;
        }

        now = tg_now_ns();
        due = kick ? 0 : next_ns;
        if (due < busy_until)
            due = busy_until;
        if (now < due) {
            if (wait_wake(s, false, due - now))
                kick = true;
            continue;
        }

        cur = atomic_load(&s->current);
        if (atomic_load(&s->in_use) == 1 - cur) {
            busy_until = now + BUSY_RETRY_NS; /* 메인이 아직 옛 표를 읽고 있다 */
            continue;
        }

        kick = false;
        scan_once(s, cur); /* 실패하면 간격을 두고 다시 시도한다 */
        next_ns = tg_now_ns() + interval_ns;
    }
    return NULL;
}

static void close_fd(int *fd)
{
    if (*fd >= 0)
        close(*fd);
    *fd = -1;
}

static void close_fds(struct tg_scanner *s)
{
    close_fd(&s->proc_fd);
    close_fd(&s->wake_fd);
}

void tg_scanner_set_min_bytes(struct tg_scanner *s, uint64_t min_bytes)
{
    atomic_store(&s->min_bytes, min_bytes);
}

int tg_scanner_start(struct tg_scanner *s, const char *parent, const char *match, uint64_t min_bytes,
                     uint32_t interval_ms)
{
    pthread_attr_t attr;
    size_t plen = strlen(parent);
    int rc;

    s->started = false; /* 시작에 실패한 뒤 tg_scanner_stop을 불러도 안전하도록 가장 먼저 */
    if (plen >= sizeof(s->parent) || interval_ms == 0)
        return -EINVAL;

    memset(&s->thread, 0, sizeof(s->thread));
    tg_targets_init(&s->tbl[0]);
    tg_targets_init(&s->tbl[1]);
    atomic_init(&s->min_bytes, min_bytes);
    atomic_init(&s->current, 0);
    atomic_init(&s->in_use, -1);
    atomic_init(&s->stop, false);
    atomic_init(&s->scans, 0);
    atomic_init(&s->scan_errors, 0);
    atomic_init(&s->open_errors, 0);
    atomic_init(&s->watching, false);
    atomic_init(&s->watch_gen, 0);
    atomic_init(&s->max_scan_us, 0);
    s->proc_fd = -1;
    s->wake_fd = -1;
    memcpy(s->parent, parent, plen + 1);
    s->interval_ms = interval_ms;
    if (match != NULL) {
        if (strlen(match) >= sizeof(s->match))
            return -EINVAL;
        memcpy(s->match, match, strlen(match) + 1);
        s->tbl[0].match = s->match;
        s->tbl[1].match = s->match;
    }

    s->proc_fd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s->proc_fd < 0)
        return -errno;
    s->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (s->wake_fd < 0) {
        rc = -errno;
        close_fds(s);
        return rc;
    }

    rc = pthread_attr_init(&attr);
    if (rc == 0) {
        rc = pthread_attr_setstacksize(&attr, TG_SCANNER_STACK_BYTES);
        if (rc == 0)
            rc = pthread_create(&s->thread, &attr, scan_main, s);
        pthread_attr_destroy(&attr);
    }
    if (rc != 0) {
        close_fds(s);
        return -rc;
    }
    s->started = true;
    return 0;
}

void tg_scanner_watch(struct tg_scanner *s, bool on)
{
    if (on)
        atomic_fetch_add(&s->watch_gen, 1);
    atomic_store(&s->watching, on);
    if (on)
        wake(s);
    /* 끝날 때는 깨우지 않는다. 다음 예정 시각에 깨어나 관찰이 끝난 것을 보고 다시 잠든다 */
}

bool tg_scanner_checked(struct tg_scanner *s, const struct tg_targets *t)
{
    return t->watch_gen == atomic_load(&s->watch_gen);
}

bool tg_scanner_incomplete(const struct tg_targets *t, uint64_t now_ns, uint64_t hold_ns)
{
    return t->incomplete_ns != 0 && (now_ns < t->incomplete_ns || now_ns - t->incomplete_ns < hold_ns);
}

const struct tg_targets *tg_scanner_acquire(struct tg_scanner *s)
{
    for (;;) {
        int idx = atomic_load(&s->current);

        atomic_store(&s->in_use, idx);
        /* 표를 잡는 사이에 교체됐으면 다시 시도한다. */
        if (atomic_load(&s->current) == idx)
            return &s->tbl[idx];
    }
}

void tg_scanner_release(struct tg_scanner *s)
{
    atomic_store(&s->in_use, -1);
}

void tg_scanner_stop(struct tg_scanner *s)
{
    int cur;

    if (!s->started)
        return;
    atomic_store(&s->stop, true);
    wake(s);
    pthread_join(s->thread, NULL);
    s->started = false;

    /* 두 표는 fd를 공유하므로 공개 표에 없는 것부터 닫고 나머지를 닫는다. */
    cur = atomic_load(&s->current);
    tg_targets_release(&s->tbl[1 - cur], &s->tbl[cur]);
    tg_targets_release(&s->tbl[cur], NULL);
    close_fds(s);
}
