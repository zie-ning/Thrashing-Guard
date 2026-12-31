/*
 * targets.h - 종료 후보 프로세스 표
 *
 * /proc을 훑어 익명 메모리(RssAnon)가 min_bytes 이상인 프로세스를 고정 크기 표에 담는다. 항목마다 pidfd와
 * /proc/<pid>/status의 fd를 열어 둔다. 둘 다 PID 번호가 아니라 그 프로세스에 묶이므로, 프로세스가 끝나고
 * PID가 재사용되어도 다른 프로세스로 착각하지 않는다. 판단 루프는 경로 탐색 없이 pread로 크기를 읽는다.
 *
 * 표를 만드는 쪽(스캔 스레드)과 읽는 쪽(메인 루프)이 이중 버퍼로 나뉜다. 두 표는 같은 항목의
 * fd를 공유하므로, 닫는 책임은 tg_targets_release 한 곳에 모아 둔다.
 *
 * 담은 뒤에는 작아져도 남기고, 칸이 모자랄 때만 min_bytes 미만인 것을 뺀다(docs/design/candidate-table.md).
 * 보호 대상도 담는다. 가장 큰 원인이 보호 대상이라 다른 것을 종료했다면 로그에서 알 수 있어야 한다.
 *
 * 힙 할당을 하지 않는다. 디렉터리는 getdents64 시스템 콜과 스택 버퍼로 읽는다.
 */
#ifndef TG_TARGETS_H
#define TG_TARGETS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "protect.h"

#define TG_MAX_TARGETS 32
#define TG_COMM_CAP 16 /* 커널의 프로세스 이름은 최대 15자다 */

struct tg_target {
    uint64_t pid;
    int pidfd;              /* 종료 신호를 보낼 대상 */
    int status_fd;          /* /proc/<pid>/status */
    uint64_t first_seen_ns; /* 표에 처음 담은 단조 시각. 유예를 이때부터 센다 */
    uint8_t protect;        /* 마지막 스캔에서 확인한 tg_protect_state. 종료 직전에 다시 확인한다 */
    char comm[TG_COMM_CAP]; /* 프로세스 이름. 로그용 */
    char unit[TG_UNIT_CAP]; /* 서비스 이름(protect.h). 로그용 */
};

struct tg_targets {
    struct tg_target t[TG_MAX_TARGETS];
    uint32_t n;
    uint32_t skipped; /* 표가 가득 차서 빠진 후보 수 */
    uint32_t unopened; /* 이번 스캔에서 열거나 읽지 못해 빠졌을 수 있는 후보 수. 끝난 것은 세지 않는다 */
    uint64_t incomplete_ns; /* 이번 관찰에서 unopened가 이어지기 시작한 시각. 없으면 0(tg_scanner_incomplete) */
    struct tg_protect_extra extra; /* 추가 보호 명단. tg_targets_init이 빈 명단으로 둔다 */
    uint64_t min_bytes;  /* 새로 담을 최소 RssAnon. 0이면 크기를 보지 않는다. tg_targets_init이 0으로 둔다 */
    unsigned watch_gen;  /* 몇 번째 관찰에서 만든 표인가(tg_scanner_checked) */
};

void tg_targets_init(struct tg_targets *t);

/*
 * t의 항목 중 keep에 같은 fd로 살아 있지 않은 것의 fd를 닫고 t를 비운다.
 * keep이 NULL이면 전부 닫는다. 이중 버퍼에서 한쪽 표를 버릴 때 쓴다.
 */
void tg_targets_release(struct tg_targets *t, const struct tg_targets *keep);

/*
 * proc_fd(/proc)를 다시 훑어 next를 새로 만든다.
 *   - cur에 이미 있고 살아 있는 항목은 fd와 first_seen_ns를 그대로 가져온다(fd 공유).
 *   - 새 항목은 next->min_bytes 이상일 때만 담고 first_seen_ns를 now_ns로 둔다.
 *   - 표가 가득 차면 옮겨 온 항목 중 min_bytes 미만이면서 가장 작은 것을 빼고 담는다.
 *     그런 항목이 없으면 담지 않고 next->skipped를 늘린다.
 *   - 살아 있는지 확인하지 못한 항목(끝난 것과 다른 오류)은 그대로 옮긴다. 종료 직전에 다시 확인한다.
 *   - 새 항목을 열거나 읽지 못하면 담지 않고 next->unopened를 늘린다. 그 사이 끝난 것과 익명 메모리가
 *     없는 것(커널 스레드, 좀비)은 후보가 아니므로 세지 않는다.
 *   - 담은 항목은 모두 보호 여부와 서비스 이름을 다시 확인한다.
 * next와 cur는 서로 다른 표여야 한다. cur가 NULL이면 처음 만드는 것이다.
 * 실패하면 next는 비워지고 새로 연 fd는 닫힌다. cur는 건드리지 않는다.
 */
int tg_targets_rebuild(struct tg_targets *next, const struct tg_targets *cur, int proc_fd, uint64_t now_ns);

/* PID로 찾는다. 없으면 NULL. */
const struct tg_target *tg_targets_find(const struct tg_targets *t, uint64_t pid);

#endif /* TG_TARGETS_H */
