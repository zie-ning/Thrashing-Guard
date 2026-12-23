/*
 * scanner.h - 후보 cgroup 표를 필요할 때만 갱신하는 스캔 스레드
 *
 * 디렉터리를 읽는 일은 스래싱 중에 블록될 수 있다. 메인 루프가 거기서 멈추면 감지 자체를
 * 못 하므로, 스캔은 별도 스레드가 맡고 메인 루프는 완성된 표만 읽는다.
 *
 * 평소에는 잠들어 있다가 cgroup이 생기거나 사라질 때(inotify) 목록과 발견 시각만 갱신한다.
 * 보호 설정(oom_score_adj)은 관찰 중(tg_scanner_watch)에만 interval_ms마다 확인한다.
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
    atomic_bool watching; /* 관찰 중. 목록과 보호 설정을 interval_ms마다 다시 확인한다 */
    atomic_uint watch_gen;   /* 관찰이 시작된 횟수. 표가 이번 관찰에서 확인한 것인지 가린다 */
    atomic_uint scans;       /* 성공한 스캔 횟수 (통계) */
    atomic_uint scan_errors; /* 실패한 스캔 횟수 (통계) */
    atomic_uint max_scan_us; /* 끝난 스캔 한 번에 걸린 최대 시간 (통계) */
    _Atomic uint64_t min_bytes; /* 표에 새로 담을 최소 memory.current. 메인이 갱신한다 */
    pthread_t thread;
    bool started;
    char parent[TG_CFG_PATH_CAP];
    char match[TG_CFG_MATCH_CAP]; /* 후보 이름 패턴 복사본. 두 표의 match가 이것을 가리킨다 */
    uint32_t interval_ms; /* 관찰 중 스캔 주기이자, 평소 스캔 사이의 최소 간격 */
    int proc_fd; /* /proc 디렉터리. 보호 상태 계산에 쓴다 */
    int ino_fd;  /* parent 아래 cgroup의 생성·삭제 알림 */
    int ino_wd;
    int wake_fd; /* 메인이 관찰 시작과 종료를 알리는 eventfd */
};

/*
 * 첫 스캔을 동기로 끝낸 뒤 스레드를 시작한다. 이때 담은 항목도 그 시각부터 유예한다.
 * min_bytes는 표에 새로 담을 최소 memory.current다(0이면 크기를 보지 않는다).
 * 첫 스캔이나 생성·삭제 감시(inotify) 등록이 실패하면 스레드를 만들지 않고 음수 errno를 돌려준다.
 */
int tg_scanner_start(struct tg_scanner *s, const char *parent, const char *match, uint64_t min_bytes,
                     uint32_t interval_ms);

/* 다음 스캔부터 쓸 최소 크기를 바꾼다. 실행 중 MemTotal이 바뀌어도 judge의 크기 자격과 맞게 한다. */
void tg_scanner_set_min_bytes(struct tg_scanner *s, uint64_t min_bytes);

/*
 * 관찰의 시작과 끝을 알린다. 시작하면 스캔 스레드를 바로 깨워 목록과 보호 설정을 확인하게 한다.
 * 기다리지 않으므로 메인 루프에서 불러도 된다.
 */
void tg_scanner_watch(struct tg_scanner *s, bool on);

/*
 * 잡고 있는 표 t의 보호 상태가 이번 관찰이 시작된 뒤에 확인한 것이면 true.
 * false면 관찰을 시작하며 깨운 스캔이 아직 끝나지 않은 것이므로 종료 대상을 정하지 않는다.
 */
bool tg_scanner_checked(struct tg_scanner *s, const struct tg_targets *t);

/* 공개된 표를 잡는다. 반드시 tg_scanner_release로 놓아야 한다. */
const struct tg_targets *tg_scanner_acquire(struct tg_scanner *s);
void tg_scanner_release(struct tg_scanner *s);

/* 스레드를 멈추고 합치고 모든 fd를 닫는다. 여러 번 불러도 안전하다. */
void tg_scanner_stop(struct tg_scanner *s);

#endif /* TG_SCANNER_H */
