/*
 * judge.h - 스래싱 판단 (순수 함수)
 *
 * "지금 스래싱인가, 맞다면 누구를 종료할까, 지금 종료해도 되는가"를 결정한다.
 * 파일을 읽거나 종료를 실행하지 않는다. 호출자가 숫자(누적 카운터, 메모리 양, 시각)를 넘기고
 * 결정을 받는다. 그래서 실제 시계나 /proc 없이 단위 테스트가 가능하다.
 * 힙 할당을 하지 않는다. 상태는 모두 이 구조체 안의 고정 배열이다.
 * 규칙의 이유는 docs/design/overview.md와 docs/design/victim-selection.md에 있다.
 *
 * 흐름:
 *   대기 -- tg_judge_trigger --> 관찰
 *   관찰: 샘플마다 시스템 memory full, io full 증가분과 후보별 사용량을 최근 N초 윈도에 쌓는다.
 *     두 경로 중 하나가 충족되면 종료를 검토한다(io 경로는 io_full_pct=0이면 꺼진다).
 *       memory 경로: 평균 memory full >= X          이고 MemAvailable <= Y%
 *       io 경로    : 평균 io full     >= Z          이고 MemAvailable <= Y_io%
 *       굳어진 livelock에서는 memory full이 낮아지고 io full이 높아져서 memory 경로만으로는 놓친다.
 *     - 평균 memory full < X/2 이고 (io 경로가 꺼졌거나 평균 io full < Z/2) -> 대기로 복귀 (CALM)
 *     - 두 경로 모두 미충족, CALM도 아님  -> 계속 관찰
 *     - 어느 경로의 평균 조건을 충족했으나 그 경로의 MemAvailable 조건을 못 채우면 건너뜀(MEM_AVAILABLE)
 *     - 충족하면 후보를 고른다.
 *   후보 선택:
 *     제외: 보호 대상, 이미 종료 신호를 보낸 것, 윈도가 덜 찬 것. 보호 여부는 엔진이 종료 직전에 다시
 *           확인하고, 종료할 수 없으면 tg_judge_next로 다음 후보를 받는다.
 *     유예: 1등이 유예 중이면 다른 후보를 대신 종료하지 않고 기다린다. 기다린 시간은 관찰마다 합쳐
 *           grace_sec까지다. 큰 프로세스가 죽고 새로 뜨기를 반복해도 종료가 끝없이 밀리지 않는다.
 *     자격: 윈도 안 최대 사용량이 전체 메모리의 min_size_pct 이상
 *     순위: 증가량(최대 - 윈도 첫 샘플)이 전체의 min_growth_pct 이상인 후보 중 증가량이 가장 큰 것.
 *           없으면 최대 사용량이 가장 큰 것. 동률이면 샘플 후보 배열에서 앞에 있는 것.
 *     자격 있는 후보가 없으면 건너뜀(NO_CULPRIT, 보호 대상뿐이면 NO_KILLABLE), 쿨다운·시간당 상한에 걸리면 건너뜀,
 *     통과하면 종료 결정을 내고 대기로 복귀한다.
 *
 * 평균 full 비율은 윈도 안의 실제 경과 시간으로 나눈다(샘플 간격이 흔들려도 정확하도록).
 * 비율은 100배한 정수다. 예: 12.34% -> 1234.
 */
#ifndef TG_JUDGE_H
#define TG_JUDGE_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "policy.h"
#include "targets.h"

/* 최근 n칸의 증가분을 담는 고정 배열 윈도 (시스템 full, 샘플 간 경과 시간) */
struct tg_win {
    uint32_t v[TG_MAX_WINDOW_SAMPLES];
    uint64_t sum;
    uint32_t head;
    uint32_t filled;
};

/*
 * 최근 사용량(KiB, 64비트라 수 TiB 호스트에서도 포화하지 않는다)과 각 샘플의 시각.
 * 칸 수가 아니라 시간으로 관리한다: 가장 오래된 샘플을 빼도 윈도가 대표하는 시간(span)을 채우면 뺀다.
 * 가장 오래된 칸은 (head - filled) 위치다.
 */
struct tg_memwin {
    uint64_t kib[TG_MAX_WINDOW_SAMPLES];
    uint64_t ns[TG_MAX_WINDOW_SAMPLES];
    uint32_t head;
    uint32_t filled;
};

struct tg_judge_slot {
    bool used;
    uint64_t pid;
    uint64_t first_seen_ns; /* PID가 재사용되면 달라진다. 달라지면 윈도를 버린다 */
    struct tg_memwin mem;
};

/* 종료를 결정한 경로. memory 경로가 충족되면 io 경로보다 먼저 쓴다. */
enum tg_judge_path {
    TG_PATH_NONE = 0,
    TG_PATH_MEM,
    TG_PATH_IO,
};

enum tg_judge_reason {
    TG_R_NONE = 0,
    TG_R_CALM,          /* 압력이 가라앉아 관찰을 끝냈다 */
    TG_R_MEM_AVAILABLE, /* 압력은 높지만 MemAvailable이 아직 충분하다 */
    TG_R_STALE_TARGETS, /* 이번 관찰의 스캔이 끝나지 않았거나 열지 못한 후보가 있다. 종료하지 않는다 */
    TG_R_NO_CANDIDATE,  /* 판단할 수 있는 후보가 없다 (유예·윈도 덜 참) */
    TG_R_NO_CULPRIT,    /* 후보는 있으나 모두 자격(최소 사용량) 미달이다 */
    TG_R_NO_KILLABLE,   /* 자격 있는 후보가 보호 대상이거나 이미 종료 신호를 보낸 것뿐이다 */
    TG_R_GRACE,         /* 1등이 유예 중이다. 다른 후보를 대신 종료하지 않는다 */
    TG_R_COOLDOWN,      /* 쿨다운 중 */
    TG_R_HOURLY_LIMIT,  /* 시간당 상한 도달 */
};

enum tg_judge_kind {
    TG_J_IDLE = 0, /* 대기 중이거나 관찰을 끝냈다 (reason 참조) */
    TG_J_WATCHING, /* 관찰 중. 아직 결정할 것이 없다 */
    TG_J_SKIP,     /* 종료 조건은 충족했으나 건너뛴다 (reason 참조). 같은 사유는 한 번만 알린다 */
    TG_J_KILL,     /* cand_index의 후보를 종료하라 */
};

/* 후보 한 개의 이번 샘플 기준 지표. 로그와 사후 점검용 */
struct tg_cand_stat {
    bool ready;      /* 윈도가 가득 찼다 */
    bool in_grace;   /* 유예 중 */
    bool is_protected; /* 보호 대상. 순위에 넣지 않는다 */
    bool killed;     /* 이미 종료 신호를 보냈다. 순위에 넣지 않는다 */
    bool qualified;  /* 원인일 수 있다: (ready || 유예 중) && 최대 사용량 >= 최소. 보호 대상도 포함 */
    bool eligible;   /* 지금 종료할 수 있다: qualified && !유예 && !보호 && !killed */
    bool growing;    /* 증가량 >= 최소 증가 */
    uint64_t max_bytes;    /* 윈도 안 최대 사용량. ready도 유예 중도 아니면 0 */
    uint64_t growth_bytes; /* 최대 - 윈도 첫 샘플. ready도 유예 중도 아니면 0 */
};

struct tg_decision {
    enum tg_judge_kind kind;
    enum tg_judge_reason reason;
    int32_t cand_index;      /* KILL일 때 샘플 후보 배열의 번호, 아니면 -1 */
    uint32_t sys_avg_x100;   /* 시스템 평균 memory full. 윈도가 덜 찼으면 0 */
    uint32_t io_avg_x100;    /* 시스템 평균 io full. io 경로가 꺼졌거나 윈도가 덜 찼으면 0 */
    bool window_full;        /* 윈도가 차서 두 경로를 판정했다. path가 NONE이면 스래싱이 아니다 */
    enum tg_judge_path path; /* 평균 조건과 MemAvailable 조건을 모두 충족한 경로. 건너뜀이면 NONE */
    uint32_t avail_x100;     /* MemAvailable / 전체 메모리 (100배한 %). 확인 전이면 0 */
    uint64_t cand_max_bytes; /* KILL일 때 선택된 후보의 값 */
    uint64_t cand_growth_bytes;
    bool cand_growing;
};

struct tg_judge {
    /* 설정 복사본 */
    uint32_t nsamples;
    uint64_t interval_ns;
    uint64_t span_us; /* 윈도가 대표하는 시간(칸 수 x 샘플 간격). 샘플 사이가 이보다 벌어지면 윈도를 버린다 */
    uint32_t full_pct;
    uint32_t mem_avail_pct;
    uint32_t io_pct;       /* Z. 0이면 io 경로 꺼짐 */
    uint32_t io_avail_pct; /* Y_io */
    uint32_t min_size_pct;
    uint32_t min_growth_pct;
    uint32_t grace_sec;

    bool watching;
    enum tg_judge_reason last_skip;
    uint64_t held_ns;    /* 이번 관찰에서 유예 때문에 기다린 시간의 합 */
    uint64_t tick_dt_ns; /* 직전 샘플과의 간격. held_ns에 더하면 0으로 만든다 */

    bool sys_has_prev;
    uint64_t sys_prev_total_us;
    uint64_t sys_prev_now_ns;
    uint64_t io_prev_total_us;
    struct tg_win sys_full; /* 시스템 memory full stall 증가분(us) */
    struct tg_win io_full;  /* 시스템 io full stall 증가분(us). sys_dt를 함께 쓴다 */
    struct tg_win sys_dt;   /* 샘플 간 경과 시간(us) */

    struct tg_judge_slot slot[TG_MAX_TARGETS];

    struct tg_cand_stat stat[TG_MAX_TARGETS];
    uint32_t nstat;
};

/* 샘플 한 개 안의 후보 한 개 */
struct tg_cand_sample {
    uint64_t pid;           /* first_seen_ns와 함께 후보의 신원이다 */
    const char *name;       /* 프로세스 이름. 로그용 */
    const char *unit;       /* 서비스 이름. 로그용 */
    uint64_t mem_bytes;     /* RssAnon. unread면 쓰지 않는다 */
    uint64_t first_seen_ns; /* tg_target.first_seen_ns */
    bool is_protected;      /* 마지막 스캔에서 보호 대상이었다 */
    bool killed;            /* 이미 종료 신호를 보냈는데 아직 끝나지 않았다 */
    bool unread;            /* 프로세스는 있는데 이번에 사용량을 읽지 못했다. 최근 span 안의 기록으로 판단한다 */
};

struct tg_sample {
    uint64_t now_ns;
    uint64_t sys_full_total_us;  /* /proc/pressure/memory full total */
    bool io_valid;               /* io_full_total_us가 유효하다 */
    uint64_t io_full_total_us;   /* /proc/pressure/io full total */
    uint64_t mem_available_bytes;
    uint64_t mem_total_bytes;
    bool targets_stale; /* 후보 표가 이번 관찰에서 만든 것이 아니거나, 열지 못한 후보가 있다 */
    const struct tg_cand_sample *cand;
    uint32_t ncand;
};

/* cfg에서 판단에 쓰는 값(윈도 칸 수, 임계, 자격, 유예)을 복사한다. */
void tg_judge_init(struct tg_judge *j, const struct tg_config *cfg);

/* 커널 트리거가 발화했다. 대기 중이면 관찰을 시작한다. 관찰 중이면 무시한다. */
void tg_judge_trigger(struct tg_judge *j);

/* 종료한 뒤 같은 관찰을 새 윈도로 이어 간다. 유예로 기다린 시간의 합은 남긴다. */
void tg_judge_restart(struct tg_judge *j);

/*
 * 샘플을 처리해 결정을 돌려준다. pol은 읽기만 한다. 종료 결정을 받은 호출자는
 * (dry-run이든 아니든) tg_policy_record_kill을 불러야 한다.
 * 관찰 중이 아니면 TG_J_IDLE을 돌려준다.
 */
struct tg_decision tg_judge_tick(struct tg_judge *j, const struct tg_sample *s,
                                 const struct tg_policy *pol);

/*
 * 직전 tg_judge_tick이 고른 후보를 처리할 수 없을 때 다음 후보를 고른다. exclude는 샘플 후보 배열 번호의
 * 비트 표시(1u << i)로, 이미 처리하지 못한 후보들이다. 같은 순위 규칙을 쓰고 정책은 다시 보지 않는다
 * (첫 결정에서 이미 통과했다). 찾으면 d의 후보 필드를 채우고 번호를, 없으면 TG_NEXT_NONE을 돌려준다.
 * 남은 1등이 유예 중이라 기다려야 하면 TG_NEXT_HOLD를 돌려주고 윈도를 남긴 채 관찰을 이어 간다. 다음 틱에 다시 판단한다.
 */
#define TG_NEXT_NONE (-1)
#define TG_NEXT_HOLD (-2)
int32_t tg_judge_next(struct tg_judge *j, uint32_t exclude, struct tg_decision *d);

/* 직전 tg_judge_tick의 후보별 지표. 샘플 후보 배열과 같은 순서다. */
const struct tg_cand_stat *tg_judge_stats(const struct tg_judge *j, uint32_t *n);

const char *tg_judge_reason_name(enum tg_judge_reason r);
const char *tg_judge_path_name(enum tg_judge_path p);
const char *tg_judge_kind_name(enum tg_judge_kind k);

#endif /* TG_JUDGE_H */
