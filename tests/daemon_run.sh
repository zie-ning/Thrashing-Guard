#!/bin/bash
# 새니타이저로 빌드한 데몬을 실제로 켜고 끈다. 단위 테스트에 링크하지 않는 main.c와 시작·종료 순서를 검사한다.
#
#   사용법: daemon_run.sh <데몬 실행 명령...>      (make test, make test-tsan이 부른다)
#
# 안전: 종료 모드(--no-dry-run)는 설정이 틀려 시작이 거부되는 경우에만 쓴다. 나머지는 모두 dry-run이라
# 아무것도 종료하지 않는다.
set -u

# 새니타이저가 찾은 오류를 데몬의 종료 코드(0, 2, 3, 4)와 구분한다
export ASAN_OPTIONS=exitcode=99:detect_leaks=1
export UBSAN_OPTIONS=print_stacktrace=1
export TSAN_OPTIONS=exitcode=99

DAEMON=("$@")
[ ${#DAEMON[@]} -gt 0 ] || { echo "사용법: $0 <데몬 실행 명령...>" >&2; exit 2; }

D=$(mktemp -d) || exit 1
PID=
cleanup() {
    [ -z "$PID" ] || kill -KILL "$PID" 2>/dev/null
    rm -f "$D/out" "$D/conf" "$D/log"
    rmdir "$D" 2>/dev/null
}
trap cleanup EXIT

checks=0
failed=0
fail() {
    failed=$((failed + 1))
    echo "  실패 $1"
    sed 's/^/    | /' "$D/out"
}

# expect <이름> <기대 종료 코드> <실제 종료 코드> <출력에 있어야 할 글>...
expect() {
    local name=$1 want=$2 got=$3 text

    shift 3
    checks=$((checks + 1))
    if grep -qE 'Sanitizer|runtime error:' "$D/out"; then
        fail "$name: 새니타이저가 오류를 보고했다"
        return
    fi
    if [ "$got" -ne "$want" ]; then
        fail "$name: 종료 코드 $got, 기대값 $want"
        return
    fi
    for text in "$@"; do
        if ! grep -qF -- "$text" "$D/out"; then
            fail "$name: 출력에 '$text'가 없다"
            return
        fi
    done
}

# 바로 끝나야 하는 실행. refuse <이름> <종료 코드> <출력에 있어야 할 글> <옵션...>
refuse() {
    local name=$1 want=$2 text=$3

    shift 3
    timeout -k 5 20 "${DAEMON[@]}" "$@" >"$D/out" 2>&1
    expect "$name" "$want" $? "$text"
}

# 시작한 것을 확인하고 신호로 끝낸다. run_stop <이름> <신호> <로그 파일> <출력에 있어야 할 글> <옵션...>
run_stop() {
    local name=$1 sig=$2 log=$3 text=$4 rc i

    shift 4
    "${DAEMON[@]}" "$@" >"$D/out" 2>&1 &
    PID=$!
    for ((i = 0; i < 200; i++)); do
        grep -qF 'start mode=dry-run' "$log" 2>/dev/null && break
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.05
    done
    kill "-$sig" "$PID" 2>/dev/null
    for ((i = 0; i < 200; i++)); do
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.05
    done
    if kill -KILL "$PID" 2>/dev/null; then
        echo "신호를 받고 10초 안에 끝나지 않았다" >>"$D/out"
    fi
    wait "$PID"
    rc=$?
    PID=
    [ "$log" = "$D/out" ] || cat "$log" >>"$D/out"
    expect "$name" 0 "$rc" 'start mode=dry-run' 'scan stats' "$text"
}

conf() { printf '%s\n' "$@" >"$D/conf"; }

# ---------- 시작하지 않고 끝나는 경우 ----------
refuse '도움말' 0 '--no-dry-run' --help
refuse '모르는 옵션' 2 '사용법' --no-such-option
refuse '남는 인자' 2 '알 수 없는 인자' extra
refuse '설정 파일 없음' 3 '설정 오류' --config "$D/none"
conf 'no_such_key = 1'
refuse '모르는 설정 키' 3 'no_such_key' --config "$D/conf"
conf 'log_path = relative/path'
refuse '잘못된 설정 값' 3 'log_path' --config "$D/conf"
conf 'protect_name = my-very-long-server'
refuse '너무 긴 프로세스 이름' 3 '15바이트' --config "$D/conf"
conf 'target_match = docker-*.scope'
refuse '없어진 설정 키' 3 'protect_match에 적는다' --config "$D/conf" --no-dry-run

# ---------- 스레드를 켠 뒤 시작을 거부하는 경우 ----------
# 커널은 root가 아니면 2초의 배수인 윈도만 받는다. 기본값 1초로는 등록이 거부된다
if [ "$(id -u)" -ne 0 ]; then
    refuse '트리거 등록 실패' 4 'PSI 트리거를 등록할 수 없다'
else
    echo "건너뜀 트리거 등록 실패: root로 실행 중이라 등록이 거부되지 않는다"
fi

# ---------- 켜졌다가 신호로 끝나는 경우 (윈도 2초는 root가 아니어도 등록할 수 있는 값) ----------
W='trigger_window_us = 2000000'
conf "$W"
run_stop 'dry-run과 SIGTERM' TERM "$D/out" 'protect builtin=systemd-*.service' --config "$D/conf" --dry-run
conf "$W" "log_path = $D/log" 'protect_match = redis-server.service, pg@*.service'
run_stop '로그 파일과 SIGINT' INT "$D/log" 'protect extra=redis-server.service, pg@*.service' --config "$D/conf"
conf "$W" 'protect_name = myserver, worker-*'
run_stop '프로세스 이름 명단' TERM "$D/out" 'protect name=myserver, worker-*' --config "$D/conf"
# 공백이 로그 한 줄보다 길게 이어져도 명단을 나눠 남기고 시작한다
conf "$W" "protect_match = a.service$(printf '%300s' ''), b.service"
run_stop '공백이 긴 명단' TERM "$D/out" ', b.service' --config "$D/conf"

echo "검사 ${checks}개, 실패 ${failed}개"
[ "$failed" -eq 0 ]
