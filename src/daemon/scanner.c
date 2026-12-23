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
#include <sys/inotify.h>
#include <unistd.h>

#include "match.h"
#include "mono.h"
#include "protect.h"

/* 메인이 표를 잡고 있어 건너뛰었을 때 다시 시도할 간격. 메인은 틱 하나를 처리하는 동안만 잡는다. */
#define BUSY_RETRY_NS (20ull * 1000000ull)

#define INO_MASK (IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_ONLYDIR)

/*
 * parent의 생성·삭제 감시를 등록한다. 이미 등록한 폴더면 그대로 두는 것과 같다.
 * 스캔마다 목록을 읽기 전에 부른다. parent가 지워졌다 다시 만들어져도 새 폴더를 감시하게 되고,
 * 등록과 스캔 사이에 생긴 cgroup도 알림으로 남는다.
 */
static int watch_parent(struct tg_scanner *s)
{
    int wd = inotify_add_watch(s->ino_fd, s->parent, INO_MASK);

    if (wd < 0)
        return -errno;
    if (s->ino_wd >= 0 && s->ino_wd != wd)
        (void)inotify_rm_watch(s->ino_fd, s->ino_wd); /* 옛 폴더. 이미 풀렸으면 실패해도 된다 */
    s->ino_wd = wd;
    return 0;
}

/* 밀린 알림을 모두 읽고, 목록을 다시 훑어야 하는 것이 있었는지 돌려준다. */
static bool drain_events(const struct tg_scanner *s)
{
    _Alignas(struct inotify_event) char buf[1024];
    bool changed = false;

    for (;;) {
        ssize_t n = read(s->ino_fd, buf, sizeof(buf));
        size_t off = 0;

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return changed; /* EAGAIN: 더 없음 */

        while (off + sizeof(struct inotify_event) <= (size_t)n) {
            struct inotify_event ev;
            const char *name = buf + off + sizeof(ev);

            memcpy(&ev, buf + off, sizeof(ev));
            off += sizeof(ev) + ev.len;
            if ((ev.mask & (IN_Q_OVERFLOW | IN_DELETE_SELF)) != 0)
                changed = true; /* 놓친 알림이 있거나 parent 자체가 사라졌다 */
            else if ((ev.mask & IN_ISDIR) != 0 && ev.len > 0 && tg_match_name(s->tbl[0].match, name))
                changed = true;
        }
    }
}

static void wake(const struct tg_scanner *s)
{
    uint64_t one = 1;
    ssize_t n;

    do {
        n = write(s->wake_fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    /* EAGAIN은 카운터가 가득 찬 것이고, 그러면 어차피 깨어난다 */
}

/*
 * 새 표를 만들어 공개한다. full이면 보호 설정까지 확인하고, 아니면 목록만 갱신한다.
 * 목록만 갱신할 때는 보호 상태를 확인한 시각을 그대로 둔다. 확인하지 않은 것을 최신으로 착각하지 않게.
 */
static void scan_once(struct tg_scanner *s, int cur, bool full)
{
    int nxt = 1 - cur;
    uint64_t start = tg_now_ns();
    unsigned gen = atomic_load(&s->watch_gen); /* 훑기 전에 읽는다. 도중에 시작된 관찰의 것으로 치지 않게 */
    uint64_t us;
    int rc;

    rc = watch_parent(s);
    s->tbl[nxt].min_bytes = atomic_load(&s->min_bytes);
    if (rc == 0)
        rc = tg_targets_rebuild(&s->tbl[nxt], &s->tbl[cur], s->parent, start);
    if (rc == 0) {
        /* 보호 상태까지 계산해야 공개한다. 실패하면 표가 낡아 가고 엔진이 종료를 막는다 */
        if (full) {
            rc = tg_targets_mark(&s->tbl[nxt], s->proc_fd, s->parent, start);
            s->tbl[nxt].watch_gen = gen;
        } else {
            s->tbl[nxt].scanned_ns = s->tbl[cur].scanned_ns;
            s->tbl[nxt].watch_gen = s->tbl[cur].watch_gen;
        }
    }

    us = (tg_now_ns() - start) / 1000ull;
    if (us > UINT_MAX)
        us = UINT_MAX;
    if (us > atomic_load(&s->max_scan_us))
        atomic_store(&s->max_scan_us, (unsigned)us); /* 쓰는 쪽은 이 스레드뿐이다 */

    if (rc == 0) {
        atomic_store(&s->current, nxt);
        atomic_fetch_add(&s->scans, 1);
    } else {
        atomic_fetch_add(&s->scan_errors, 1);
    }
}

/* 알림이 오거나 timeout_ns가 지날 때까지 잔다. with_ino가 false면 생성·삭제 알림에는 깨지 않는다. */
static void wait_event(const struct tg_scanner *s, bool with_ino, bool forever, uint64_t timeout_ns,
                       bool *kick, bool *dirty)
{
    struct pollfd p[2];
    uint64_t ms = (timeout_ns + 999999ull) / 1000000ull;
    int timeout = forever ? -1 : (ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms);

    p[0].fd = s->wake_fd;
    p[0].events = POLLIN;
    p[0].revents = 0;
    p[1].fd = with_ino ? s->ino_fd : -1; /* 음수 fd는 poll이 무시한다 */
    p[1].events = POLLIN;
    p[1].revents = 0;

    if (poll(p, 2, timeout) <= 0)
        return;
    if ((p[0].revents & POLLIN) != 0) {
        uint64_t v;

        if (read(s->wake_fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
            *kick = true;
    }
    if ((p[1].revents & POLLIN) != 0 && drain_events(s))
        *dirty = true;
}

static void *scan_main(void *arg)
{
    struct tg_scanner *s = arg;
    uint64_t interval_ns = (uint64_t)s->interval_ms * 1000000ull;
    uint64_t next_ns = tg_now_ns() + interval_ns; /* 이 시각 전에는 (관찰 시작이 아니면) 스캔하지 않는다 */
    uint64_t busy_until = 0;
    bool kick = false;  /* 관찰이 막 시작됐다. 간격을 기다리지 않는다 */
    bool dirty = false; /* 목록이 바뀌었거나 지난 스캔이 실패했다 */

    while (!atomic_load(&s->stop)) {
        bool watching = atomic_load(&s->watching);
        uint64_t now = tg_now_ns();
        uint64_t due;
        unsigned errors;
        int cur;

        if (!watching)
            kick = false; /* 처리하기 전에 관찰이 끝났다 */
        if (!watching && !dirty) {
            wait_event(s, true, true, 0, &kick, &dirty);
            continue;
        }

        due = kick ? 0 : next_ns;
        if (due < busy_until)
            due = busy_until;
        if (now < due) {
            /* 어차피 스캔할 예정이라 생성·삭제 알림에는 깨지 않고, 쌓인 것을 스캔 직전에 한 번에 읽는다 */
            wait_event(s, false, false, due - now, &kick, &dirty);
            continue;
        }

        cur = atomic_load(&s->current);
        if (atomic_load(&s->in_use) == 1 - cur) {
            busy_until = now + BUSY_RETRY_NS; /* 메인이 아직 옛 표를 읽고 있다 */
            continue;
        }

        (void)drain_events(s); /* 지금부터 훑으므로 앞선 알림은 처리된 셈이다 */
        kick = false;
        errors = atomic_load(&s->scan_errors);
        scan_once(s, cur, watching);
        dirty = atomic_load(&s->scan_errors) != errors; /* 실패하면 간격을 두고 다시 시도한다 */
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
    close_fd(&s->ino_fd);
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
    s->tbl[0].min_bytes = min_bytes;
    atomic_init(&s->min_bytes, min_bytes);
    atomic_init(&s->current, 0);
    atomic_init(&s->in_use, -1);
    atomic_init(&s->stop, false);
    atomic_init(&s->scans, 0);
    atomic_init(&s->scan_errors, 0);
    atomic_init(&s->watching, false);
    atomic_init(&s->watch_gen, 0);
    atomic_init(&s->max_scan_us, 0);
    s->proc_fd = -1;
    s->ino_fd = -1;
    s->ino_wd = -1;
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
    s->ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (s->ino_fd >= 0)
        s->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (s->ino_fd < 0 || s->wake_fd < 0) {
        rc = -errno;
        close_fds(s);
        return rc;
    }

    rc = watch_parent(s); /* 첫 스캔보다 먼저 */
    if (rc == 0) {
        uint64_t now = tg_now_ns();

        rc = tg_targets_rebuild(&s->tbl[0], NULL, s->parent, now);
        if (rc == 0)
            rc = tg_targets_mark(&s->tbl[0], s->proc_fd, s->parent, now);
    }
    if (rc != 0) {
        tg_targets_release(&s->tbl[0], NULL);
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
        tg_targets_release(&s->tbl[0], NULL);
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
