/*
 * scanner.h - 후보 프로세스 표를 필요할 때만 갱신하는 스캔 스레드
 *
 * /proc을 훑는 일은 스래싱 중에 블록될 수 있다. 메인 루프가 거기서 멈추면 감지 자체를
 * 못 하므로, 스캔은 별도 스레드가 맡고 메인 루프는 완성된 표만 읽는다.
 *
 * 평소에는 잠들어 있고, 관찰 중(tg_scanner_watch)에만 스캔한다. 관찰이 시작되면 바로, 그 뒤로는
 * 스캔이 끝나고 interval_ms마다 되풀이한다. 관찰이 끝나도 표와 발견 시각은 남긴다. 비우면 다음 관찰에서
 * 유예가 처음부터 다시 시작되기 때문이다. 이유는 docs/design/scan-on-pressure.md에 있다.
 *
 * 표는 두 벌이다. 스캔 스레드는 현재 표가 아닌 쪽에 새 표를 만든 뒤 한 번의 원자적 교체로
 * 공개한다. 메인 루프는 tg_scanner_acquire로 표를 잡고 쓴 뒤 tg_scanner_release로 놓는다.
 * 메인이 표를 잡고 있는 동안에는 스캔 스레드가 그 표를 건드리지 않는다(잠시 뒤 다시 시도한다).
 * 어느 쪽도 락을 잡고 기다리지 않는다.
 */
#ifndef TG_SCANNER_H
#define TG_SCANNER_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "targets.h"

#define TG_SCANNER_STACK_BYTES (64 * 1024)

struct tg_scanner {
    struct tg_targets tbl[2];
    atomic_int current; /* 공개된 표의 번호 */
    atomic_int in_use;  /* 메인이 잡고 있는 표의 번호. 없으면 -1 */
    atomic_bool stop;
    atomic_bool watching; /* 관찰 중. interval_ms마다 스캔한다 */
    atomic_uint watch_gen;   /* 관찰이 시작된 횟수. 표가 이번 관찰에서 만든 것인지 가린다 */
    atomic_uint scans;       /* 성공한 스캔 횟수 (통계) */
    atomic_uint scan_errors; /* 실패한 스캔 횟수 (통계) */
    atomic_uint open_errors; /* 열거나 읽지 못해 표에 담지 못한 후보 수의 합 (통계) */
    atomic_uint max_scan_us; /* 끝난 스캔 한 번에 걸린 최대 시간 (통계) */
    _Atomic uint64_t min_bytes; /* 표에 새로 담을 최소 RssAnon. 메인이 갱신한다 */
    pthread_t thread;
    bool started;
    char protect_match[TG_CFG_MATCH_CAP]; /* 추가 보호 명단 복사본. 두 표가 이것을 가리킨다 */
    char protect_name[TG_CFG_MATCH_CAP];
    uint32_t interval_ms; /* 관찰 중 스캔이 끝난 뒤 다음 스캔까지의 간격 */
    int proc_fd; /* /proc 디렉터리. 스캔 스레드만 쓴다 */
    int wake_fd; /* 메인이 관찰 시작과 종료를 알리는 eventfd */
};

/*
 * 빈 표로 스레드를 시작한다. 스캔은 하지 않는다. proc_path는 보통 "/proc"이고 테스트에서 바꾼다.
 * extra는 추가 보호 명단(복사한다), min_bytes는 표에 새로 담을 최소 RssAnon이다(0이면 크기를 보지 않는다).
 * 실패하면 음수 errno이고 아무것도 열려 있지 않다.
 */
int tg_scanner_start(struct tg_scanner *s, const char *proc_path,
                     const struct tg_protect_extra *extra, uint64_t min_bytes, uint32_t interval_ms);

/* 다음 스캔부터 쓸 최소 크기를 바꾼다. 실행 중 MemTotal이 바뀌어도 judge의 크기 자격과 맞게 한다. */
void tg_scanner_set_min_bytes(struct tg_scanner *s, uint64_t min_bytes);

/*
 * 관찰의 시작과 끝을 알린다. 시작하면 스캔 스레드를 바로 깨워 스캔하게 한다.
 * 기다리지 않으므로 메인 루프에서 불러도 된다.
 */
void tg_scanner_watch(struct tg_scanner *s, bool on);

/*
 * 잡고 있는 표 t가 이번 관찰이 시작된 뒤에 만든 것이면 true.
 * false면 관찰을 시작하며 깨운 스캔이 아직 끝나지 않은 것이므로 종료 대상을 정하지 않는다.
 */
bool tg_scanner_checked(struct tg_scanner *s, const struct tg_targets *t);

/*
 * 표 t를 만들 때 열지 못한 후보가 있고, 그런 스캔이 이어진 지 hold_ns가 지나지 않았으면 true.
 * 원인이 표에 빠져 있을 수 있으므로 종료 대상을 정하지 않는다. hold_ns가 지나면 false다. 계속 열지 못하는
 * 프로세스 하나 때문에 종료가 끝없이 밀리지 않게 하려는 것이다.
 */
bool tg_scanner_incomplete(const struct tg_targets *t, uint64_t now_ns, uint64_t hold_ns);

/* 공개된 표를 잡는다. 반드시 tg_scanner_release로 놓아야 한다. */
const struct tg_targets *tg_scanner_acquire(struct tg_scanner *s);
void tg_scanner_release(struct tg_scanner *s);

/* 스레드를 멈추고 합치고 모든 fd를 닫는다. 여러 번 불러도 안전하다. */
void tg_scanner_stop(struct tg_scanner *s);

#endif /* TG_SCANNER_H */
