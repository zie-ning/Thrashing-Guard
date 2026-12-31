/*
 * procinfo.h - /proc/<pid> 읽기와 pidfd
 *
 * 스캔 스레드와 메인 스레드에서 함께 쓴다. 힙 할당과 stdio를 쓰지 않는다. 경로 대신 /proc 디렉터리 fd를
 * 받는 것은 테스트에서 가짜 폴더를 쓰기 위해서다. 반환값은 성공 0(또는 fd), 실패 시 음수 errno다.
 */
#ifndef TG_PROCINFO_H
#define TG_PROCINFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TG_STATUS_BUF 8192 /* /proc/<pid>/status. 넘치면 -ENOBUFS이고 잘린 값을 믿지 않는다 */

/* 이름이 10진수 PID면 true. */
bool tg_parse_pid(const char *name, uint64_t *pid);

/* 프로세스가 끝났다는 뜻의 오류인가. 그 밖은 일시적일 수 있다. */
bool tg_proc_gone(int rc);

/* "<pid>/<file>"을 연다. */
int tg_proc_open(int proc_fd, uint64_t pid, const char *file);

/* "<pid>/<file>"을 통째로 읽는다. buf는 NUL로 끝난다. 버퍼보다 길면 -ENOBUFS다. */
int tg_proc_read(int proc_fd, uint64_t pid, const char *file, char *buf, size_t cap, size_t *len);

/*
 * status 내용에서 RssAnon(KiB)을 읽는다. 줄이 없으면 false다. 커널 스레드와, 이미 메모리를 내놓은
 * 프로세스(좀비)는 이 줄이 없다.
 */
bool tg_status_anon(const char *buf, size_t len, uint64_t *kib);

/* status 내용에서 프로세스 이름을 읽는다. 로그 한 칸에 쓸 수 있게 글자·숫자와 "._-/:@+" 밖은 '_'로 바꾼다. */
void tg_status_comm(const char *buf, size_t len, char *out, size_t cap);

/* 부호 있는 작은 10진수 하나로 된 내용을 읽는다(oom_score_adj, memory.oom.group). */
bool tg_parse_small_int(const char *buf, size_t len, long *out);

/* pidfd는 PID가 아니라 프로세스 자체를 가리키므로 PID가 재사용되어도 다른 프로세스를 가리키지 않는다. */
int tg_pidfd_open(uint64_t pid);

/* 신호를 보낸다. sig가 0이면 살아 있는지만 본다. 이미 끝났으면 -ESRCH. */
int tg_pidfd_signal(int pidfd, int sig);

#endif /* TG_PROCINFO_H */
