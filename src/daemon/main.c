/*
 * main.c - thrash-guard 데몬 진입점
 *
 * 시작 순서: 신호 막기(스레드 생성 전) -> 설정 -> 로그 시작 -> 자기 보호 -> 스캔 스레드 시작
 *           -> 엔진 -> PSI 트리거 등록 -> 이벤트 루프.
 * 실행 환경이 맞지 않거나 트리거 등록에 실패하면 시작을 거부한다(안전장치가 켜진 척하지 않기 위해).
 *
 * 이 파일은 초기화 단계라 stdio를 쓴다. 핵심 경로(이벤트 루프 이후)에서는 쓰지 않는다.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "engine.h"
#include "envcheck.h"
#include "loop.h"
#include "protect.h"
#include "procfs.h"
#include "scanner.h"
#include "selfprot.h"

enum { EXIT_USAGE = 2, EXIT_CONFIG = 3, EXIT_RUNTIME = 4 };

#define SCAN_INTERVAL_MS 1000 /* 관찰 중 스캔이 끝난 뒤 다음 스캔까지의 간격 (임시) */
#define STACK_PREFAULT_BYTES (64 * 1024)

/* 구조체가 커서(수십 KiB) 정적으로 둔다. mlockall 대상에도 포함된다. */
static struct tg_log g_log;
static struct tg_scanner g_scanner;
static struct tg_engine g_engine;

static void usage(FILE *out)
{
    fputs("사용법: thrash-guard [옵션]\n"
          "  --config <경로>   설정 파일 (key=value). 없으면 기본값만 쓴다\n"
          "  --dry-run         판단만 기록하고 종료는 하지 않는다 (기본)\n"
          "  --no-dry-run      실제로 프로세스를 종료한다\n"
          "  --foreground      (호환용) 현재는 항상 전면에서 실행한다\n"
          "  --help            이 도움말\n",
          out);
}

static void print_config(const struct tg_config *c, bool foreground)
{
    fprintf(stderr,
            "thrash-guard 유효 설정:\n"
            "  모드: %s%s\n"
            "  보호(기본): %s\n"
            "  보호(protect_match): %s\n"
            "  보호(protect_name): %s\n"
            "  trigger: full %u/%u us\n"
            "  판단: 최근 %u초 평균 full >= %u%% (샘플 %u ms, %u칸)\n"
            "  io 경로: 평균 io full >= %u%% 이고 가용 메모리 <= %u%% (0이면 끔)\n"
            "  안전장치: grace %u초, cooldown %u초, 시간당 최대 %u회\n"
            "  로그: %s (링버퍼 %u KiB)\n"
            "  자기 보호: mlock=%s, oom_score_adj=%d\n",
            c->dry_run ? "dry-run (종료하지 않음)" : "실제 종료",
            foreground ? ", foreground" : "", TG_PROTECT_BUILTIN,
            c->protect_match[0] != '\0' ? c->protect_match : "없음",
            c->protect_name[0] != '\0' ? c->protect_name : "없음",
            (unsigned)c->trigger_stall_us, (unsigned)c->trigger_window_us,
            (unsigned)c->sustain_sec, (unsigned)c->full_pct, (unsigned)c->sample_interval_ms,
            (unsigned)tg_config_window_samples(c), (unsigned)c->io_full_pct, (unsigned)c->io_mem_avail_pct,
            (unsigned)c->startup_grace_sec,
            (unsigned)c->cooldown_sec, (unsigned)c->max_kills_per_hour,
            c->log_path[0] != '\0' ? c->log_path : "표준 오류", (unsigned)c->log_ring_kb,
            c->mlock ? "yes" : "no", (int)c->oom_score_adj);
}

static void report_cfg_error(const char *path, int rc, const struct tg_cfg_err *e)
{
    fprintf(stderr, "thrash-guard: 설정 오류:");
    if (path != NULL)
        fprintf(stderr, " %s", path);
    if (e->line > 0)
        fprintf(stderr, ":%d", e->line);
    if (e->key[0] != '\0')
        fprintf(stderr, ": %s", e->key);
    fprintf(stderr, ": %s", e->msg != NULL ? e->msg : "원인 불명");
    if (rc != -EINVAL && rc != -EPERM)
        fprintf(stderr, " (%s)", strerror(-rc));
    fputc('\n', stderr);
}

static void log_msg(enum tg_log_level lv, const char *msg)
{
    struct tg_buf b;

    if (tg_log_begin(&g_log, lv, &b)) {
        tg_buf_str(&b, msg);
        tg_log_end(&g_log, &b);
    }
}

/* 후보 표에 담을 최소 크기: 전체 메모리의 pct%. 종료 자격(judge)과 같은 올림 기준이다 */
static int read_min_bytes(uint32_t pct, uint64_t *out)
{
    char buf[8192];
    struct tg_meminfo mi;
    uint64_t found = 0;
    size_t len = 0;
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    int rc;

    if (fd < 0)
        return -errno;
    rc = tg_read_fd(fd, buf, sizeof(buf), &len);
    close(fd);
    if (rc == 0)
        rc = tg_meminfo_parse(buf, len, &mi, &found);
    if (rc != 0)
        return rc;
    if ((found & 1u) == 0) /* MemTotal은 tg_meminfo_fields의 0번 */
        return -EINVAL;
    *out = (mi.mem_total_kb * pct + 99) / 100 * 1024;
    return 0;
}

/* 보호 명단을 남긴다. 한 줄에 다 들어가지 않을 수 있어 쉼표에서 나눈다. */
static void log_protect_list(const char *key, const char *extra)
{
    struct tg_buf b;

    while (*extra != '\0') {
        char part[200];
        size_t n = strlen(extra);

        if (n >= sizeof(part)) {
            n = sizeof(part) - 1;
            while (n > 0 && extra[n - 1] != ',')
                n--;
            if (n == 0) /* 공백이 길게 이어지면 쉼표가 없을 수 있다 */
                n = sizeof(part) - 1;
        }
        memcpy(part, extra, n);
        part[n] = '\0';
        extra += n;
        if (tg_log_begin(&g_log, TG_LOG_INFO, &b)) {
            tg_buf_str(&b, "protect");
            tg_buf_kv_str(&b, key, part);
            tg_log_end(&g_log, &b);
        }
    }
}

/* 데몬 본체. 시작 단계의 오류는 stderr로 알리고 시작을 거부한다. */
static int run_daemon(const struct tg_config *cfg)
{
    const struct tg_protect_extra extra = {cfg->protect_match, cfg->protect_name};
    struct tg_selfprot_opts sp;
    struct tg_selfprot_result spr;
    struct tg_loop_fds fds;
    struct tg_env_report env;
    bool env_fail = false;
    uint64_t min_bytes = 0;
    int sig_fd;
    int trigger_fd;
    int rc;

    /* 어떤 스레드보다 먼저 신호를 막는다. 새 스레드가 이 설정을 물려받는다. */
    sig_fd = tg_signals_block();
    if (sig_fd < 0) {
        fprintf(stderr, "thrash-guard: 신호 설정 실패: %s\n", strerror(-sig_fd));
        return EXIT_RUNTIME;
    }

    rc = tg_log_start(&g_log, cfg);
    if (rc != 0) {
        fprintf(stderr, "thrash-guard: 로그 시작 실패: %s\n", strerror(-rc));
        return EXIT_RUNTIME;
    }

    memset(&sp, 0, sizeof(sp));
    sp.mlock = cfg->mlock;
    sp.stack_prefault = STACK_PREFAULT_BYTES;
    sp.oom_score_adj = cfg->oom_score_adj;
    tg_selfprot_apply(&sp, &spr);
    if (spr.mlock_err > 0)
        log_msg(TG_LOG_WARN, "self protection: mlockall failed");
    if (spr.oom_adj_err > 0)
        log_msg(TG_LOG_WARN, "self protection: oom_score_adj failed");

    rc = read_min_bytes(cfg->min_size_pct, &min_bytes);
    if (rc != 0) {
        fprintf(stderr, "thrash-guard: /proc/meminfo를 읽을 수 없다: %s\n", strerror(-rc));
        goto fail_log;
    }

    rc = tg_scanner_start(&g_scanner, "/proc", &extra, min_bytes, SCAN_INTERVAL_MS);
    if (rc != 0) {
        fprintf(stderr, "thrash-guard: 스캔 스레드를 시작할 수 없다: %s\n", strerror(-rc));
        goto fail_log;
    }

    /* 실행 환경 점검: 종료 때에야 드러날 문제를 시작 때 알린다. 실제 종료 모드에서는 시작을 거부한다. */
    tg_env_check("/sys/fs/cgroup", "/proc", &env);
    for (int i = 0; i < env.n; i++) {
        if (cfg->dry_run) {
            log_msg(TG_LOG_WARN, env.issue[i]);
        } else {
            fprintf(stderr, "thrash-guard: 환경 점검 실패: %s\n", env.issue[i]);
            env_fail = true;
        }
    }
    if (env_fail) {
        fputs("  --dry-run으로는 시작할 수 있지만 실제 종료는 동작하지 않는다.\n", stderr);
        goto fail_scanner;
    }

    rc = tg_engine_init(&g_engine, cfg, &g_log, &g_scanner, "/proc/pressure/memory",
                        "/proc/pressure/io", "/proc/meminfo", "/proc", "/sys/fs/cgroup");
    if (rc != 0) {
        fprintf(stderr, "thrash-guard: 엔진 초기화 실패: %s\n", strerror(-rc));
        goto fail_scanner;
    }

    if (cfg->io_full_pct > 0 && g_engine.reader.io_fd < 0)
        log_msg(TG_LOG_WARN, "/proc/pressure/io unavailable, io path disabled");

    if (access("/run/systemd/system", F_OK) != 0)
        log_msg(TG_LOG_WARN, "systemd is not running, services cannot be protected by name");

    trigger_fd = tg_psi_trigger_open(cfg->trigger_stall_us, cfg->trigger_window_us);
    if (trigger_fd < 0) {
        fprintf(stderr,
                "thrash-guard: PSI 트리거를 등록할 수 없다: %s\n"
                "  root 권한과 PSI 지원(커널 4.20 이상, psi=0이 아님)이 필요하다.\n",
                strerror(-trigger_fd));
        goto fail_engine;
    }

    log_protect_list("builtin", TG_PROTECT_BUILTIN);
    log_protect_list("extra", cfg->protect_match);
    log_protect_list("name", cfg->protect_name);
    log_msg(TG_LOG_INFO, cfg->dry_run ? "start mode=dry-run" : "start mode=kill");

    fds.sig_fd = sig_fd;
    fds.trigger_fd = trigger_fd;
    fds.trigger_events = POLLPRI;
    rc = tg_loop_run(&g_engine, &fds);
    if (rc != 0)
        log_msg(TG_LOG_ERR, "loop stopped by error");
    log_msg(TG_LOG_INFO, "stop");
    tg_engine_log_summary(&g_engine);

    close(trigger_fd);
    tg_engine_close(&g_engine);
    tg_scanner_stop(&g_scanner);
    tg_log_stop(&g_log);
    return rc == 0 ? 0 : EXIT_RUNTIME;

fail_engine:
    tg_engine_close(&g_engine);
fail_scanner:
    tg_scanner_stop(&g_scanner);
fail_log:
    tg_log_stop(&g_log);
    return EXIT_RUNTIME;
}

int main(int argc, char **argv)
{
    static const struct option longopts[] = {
        {"config", required_argument, NULL, 'c'},
        {"dry-run", no_argument, NULL, 'n'},
        {"no-dry-run", no_argument, NULL, 'k'},
        {"foreground", no_argument, NULL, 'f'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    const char *config_path = NULL;
    int dry_run_override = -1; /* -1이면 설정 파일 값을 따른다 */
    bool foreground = false;
    struct tg_config cfg;
    struct tg_cfg_err err;
    int opt;
    int rc;

    while ((opt = getopt_long(argc, argv, "", longopts, NULL)) != -1) {
        switch (opt) {
        case 'c':
            config_path = optarg;
            break;
        case 'n':
            dry_run_override = 1;
            break;
        case 'k':
            dry_run_override = 0;
            break;
        case 'f':
            foreground = true;
            break;
        case 'h':
            usage(stdout);
            return 0;
        default:
            usage(stderr);
            return EXIT_USAGE;
        }
    }
    if (optind != argc) {
        fprintf(stderr, "thrash-guard: 알 수 없는 인자: %s\n", argv[optind]);
        usage(stderr);
        return EXIT_USAGE;
    }

    /* 우선순위: 기본값 -> 설정 파일 -> CLI  */
    tg_config_defaults(&cfg);
    if (config_path != NULL) {
        rc = tg_config_load(config_path, &cfg, &err);
        if (rc != 0) {
            report_cfg_error(config_path, rc, &err);
            return EXIT_CONFIG;
        }
    }
    if (dry_run_override >= 0)
        cfg.dry_run = dry_run_override == 1;

    rc = tg_config_validate(&cfg, &err);
    if (rc != 0) {
        report_cfg_error(config_path, rc, &err);
        return EXIT_CONFIG;
    }

    print_config(&cfg, foreground);
    return run_daemon(&cfg);
}
