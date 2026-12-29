/*
 * tg-load - VM 검사의 부하. run.sh가 VM 안에서 실행한다.
 *
 *   tg-load anon --size-mib N --rate-mib N --duration 초
 *       익명 메모리를 초당 rate-mib씩 목표 크기까지 늘리고, 늘린 영역 전체를 무작위로 계속 쓴다.
 *   tg-load pin --size-mib N --duration 초
 *       메모리를 잡아 mlock으로 고정하고 가만히 있는다. 커널이 회수할 수 없는 메모리다.
 *
 * 1초마다 표준 출력에 한 줄을 쓴다. 효과 검증에 쓴 부하 프로그램에서 두 모드만 그대로 옮겼다.
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE_SZ 4096UL
#define MIB (1024UL * 1024UL)
#define BATCH 256 /* 시간을 확인하는 단위(접근 횟수) */

struct opts {
    unsigned long size_mib;
    unsigned long rate_mib; /* anon: 초당 증가량. 0이면 즉시 */
    unsigned long duration; /* 초. 0이면 신호가 올 때까지 */
    unsigned long seed;
};

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 작은 난수 발생기. 재현성을 위해 시드만 같으면 같은 순서를 만든다. */
static uint64_t rng_next(uint64_t *s)
{
    uint64_t x = *s;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static int parse_ul(const char *s, unsigned long max, unsigned long *out)
{
    char *end = NULL;
    unsigned long v;

    if (s == NULL || *s == '\0' || *s == '-')
        return -1;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno != 0 || *end != '\0' || v > max)
        return -1;
    *out = v;
    return 0;
}

struct stats {
    int64_t t0_ms;
    int64_t last_ms;
    uint64_t ops;          /* 이번 구간 처리 횟수 */
    int64_t max_unit_ms;   /* 이번 구간에서 가장 오래 걸린 한 묶음/요청 */
};

static void stats_init(struct stats *s)
{
    s->t0_ms = now_ms();
    s->last_ms = s->t0_ms;
    s->ops = 0;
    s->max_unit_ms = 0;
}

/* 구간이 1초 지났으면 true를 돌려주고 구간을 초기화한다. 호출자가 줄을 출력한다. */
static int stats_due(struct stats *s, int64_t now, int64_t *elapsed_ms, int64_t *since_start_ms)
{
    if (now - s->last_ms < 1000)
        return 0;
    *elapsed_ms = now - s->last_ms;
    *since_start_ms = now - s->t0_ms;
    s->last_ms = now;
    return 1;
}

static int duration_over(const struct opts *o, const struct stats *s, int64_t now)
{
    return o->duration != 0 && (now - s->t0_ms) >= (int64_t)o->duration * 1000;
}

static int run_anon(const struct opts *o)
{
    size_t total = (size_t)o->size_mib * MIB;
    size_t total_pages = total / PAGE_SZ;
    size_t grown = 0;
    uint64_t rng = o->seed;
    uint64_t touches_total = 0;
    struct stats st;
    uint8_t *mem;

    /* NORESERVE: 예약 검사를 건너뛰고, 실제 접근한 만큼만 메모리를 쓴다. */
    mem = mmap(NULL, total, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    stats_init(&st);

    while (!stop_requested) {
        int64_t batch_start = now_ms();
        int64_t batch_end;
        int64_t elapsed;
        int64_t since;
        size_t want;
        int i;

        /* 증가: 경과 시간에 맞춰 새 페이지를 순서대로 채운다. */
        if (o->rate_mib == 0)
            want = total_pages;
        else
            want = (size_t)(((batch_start - st.t0_ms) * (int64_t)o->rate_mib * (int64_t)MIB / 1000) /
                            (int64_t)PAGE_SZ);
        if (want > total_pages)
            want = total_pages;
        while (grown < want && grown < total_pages) {
            mem[grown * PAGE_SZ] = 1;
            grown++;
            if (!(grown % BATCH))
                break; /* 시간 확인 주기를 지키기 위해 한 묶음씩 처리 */
        }

        /* 접근: 지금까지 늘린 영역 전체를 무작위로 쓴다. */
        if (grown > 0) {
            for (i = 0; i < BATCH; i++) {
                size_t idx = (size_t)(rng_next(&rng) % grown);

                mem[idx * PAGE_SZ + (touches_total & 63)]++;
                touches_total++;
                st.ops++;
            }
        } else {
            usleep(1000);
        }

        batch_end = now_ms();
        if (batch_end - batch_start > st.max_unit_ms)
            st.max_unit_ms = batch_end - batch_start;
        if (stats_due(&st, batch_end, &elapsed, &since)) {
            printf("tg-load mode=anon t_s=%" PRId64 " alloc_mib=%zu touches=%" PRIu64
                   " max_batch_ms=%" PRId64 "\n",
                   since / 1000, grown * PAGE_SZ / MIB, st.ops, st.max_unit_ms);
            fflush(stdout);
            st.ops = 0;
            st.max_unit_ms = 0;
        }
        if (duration_over(o, &st, batch_end))
            break;
    }
    munmap(mem, total);
    return 0;
}

/* 메모리를 잡아 모든 페이지를 채우고 mlock으로 고정한다. 그 뒤로는 1초마다 상태만 출력한다. */
static int run_pin(const struct opts *o)
{
    size_t size = (size_t)o->size_mib * MIB;
    size_t i;
    struct stats st;
    uint8_t *mem;

    mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (i = 0; i < size; i += PAGE_SZ)
        mem[i] = 1;
    if (mlock(mem, size) != 0) {
        perror("mlock");
        munmap(mem, size);
        return 1;
    }
    stats_init(&st);

    while (!stop_requested) {
        int64_t now;
        int64_t elapsed;
        int64_t since;

        usleep(100000);
        now = now_ms();
        if (stats_due(&st, now, &elapsed, &since)) {
            printf("tg-load mode=pin t_s=%" PRId64 " pinned_mib=%lu\n", since / 1000, o->size_mib);
            fflush(stdout);
        }
        if (duration_over(o, &st, now))
            break;
    }
    munlock(mem, size);
    munmap(mem, size);
    return 0;
}

int main(int argc, char **argv)
{
    struct opts o = {.seed = 1};
    struct sigaction sa;
    int i;

    for (i = 2; i + 1 < argc; i += 2) {
        unsigned long *dst = strcmp(argv[i], "--size-mib") == 0   ? &o.size_mib
                             : strcmp(argv[i], "--rate-mib") == 0 ? &o.rate_mib
                             : strcmp(argv[i], "--duration") == 0 ? &o.duration
                                                                  : NULL;

        if (dst == NULL || parse_ul(argv[i + 1], 1UL << 20, dst) != 0)
            break;
    }
    if (argc < 2 || i != argc || o.size_mib == 0) {
        fprintf(stderr, "사용법: tg-load anon|pin --size-mib N [--rate-mib N] [--duration 초]\n");
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (strcmp(argv[1], "anon") == 0)
        return run_anon(&o);
    if (strcmp(argv[1], "pin") == 0)
        return run_pin(&o);
    fprintf(stderr, "알 수 없는 모드: %s\n", argv[1]);
    return 2;
}
