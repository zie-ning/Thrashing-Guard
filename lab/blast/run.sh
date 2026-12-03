#!/bin/bash
# 피해 범위 실험 1회: cgroup 단위 종료가 같은 컨테이너의 정상 워커에 주는 피해를 잰다.
#
# 종료 방식(--mode)
#   cgroup  데몬이 실제 종료 모드(kill_scope=cgroup)로 컨테이너 cgroup 전체를 종료한다(이전 동작)
#   process 데몬이 실제 종료 모드(kill_scope=process)로 원인 프로세스 하나만 종료한다(확실하지 않으면 통째)
#   worker  비교군. 데몬은 dry-run으로 결정만 하고, VM 안 감시기(oracle_kill)가 그 결정이 로그에 찍히는
#           즉시 원인 워커 PID 하나만 SIGKILL한다. 원인 워커는 무거운 요청 20초 뒤 RSS가 가장 큰 워커로
#           하네스가 미리 정해 둔다. 원인을 완벽하게 골랐다고 가정한 결과이므로 이득의 상한이다.
#           데몬은 kill_scope=process라 dry-run 로그에 자기가 고른 PID와 읽기 시간을 남긴다(하네스의 원인과 비교)
#
#   VM 새로 켜기 → 앱 컨테이너(gunicorn 마스터 1 + 워커 4, --restart=always) → 회수 불가 메모리 고정
#   → 데몬(실제 종료) → 부하 생성기(VM 밖, 초당 N개) → 기준 구간 → 무거운 요청 1개(/export)
#   → 관찰 → 로그 수집 → VM 종료 → 분석(analysis.json)
#
# 무거운 요청을 맡은 워커 하나만 메모리를 늘린다. 데몬은 컨테이너 cgroup 전체를 종료하므로 나머지 워커가
# 처리 중이던 요청도 실패하고, 컨테이너가 다시 뜰 때까지 서비스가 멈춘다. 이 피해를 VM 밖 요청 기록으로 잰다.
# 디스크 처리량(10.9 MB/s)과 회수 불가 메모리(43 MiB)는 M4와 같다.
#
# 사용법: lab/blast/run.sh [옵션]
#   --mode MODE        cgroup | process | worker (기본 cgroup)
#   --id NAME          실행 이름 (기본 <mode>-kill)
#   --out DIR          결과 디렉터리 (기본 results/blast/<날짜>/<id>)
#   --size-mib N       무거운 요청이 늘릴 메모리 (기본 650)
#   --rate-mib N       초당 증가량 (기본 4)
#   --req-rate N       VM 밖 부하 생성기의 초당 요청 수 (기본 10)
#   --baseline-sec N   무거운 요청 전 기준 구간 (기본 20)
#   --observe-sec N    무거운 요청을 보낸 뒤 관찰 시간 (기본 300)
#   --pin-mib N        mlock으로 고정할 메모리 (기본 43, 0이면 쓰지 않는다)
#
# 사전 준비: lab/blast/build-image.sh로 lab/vm/images/tg-gunicorn.tar를 만들어 둔다.
set -euo pipefail

: "${VM_BPS:=10900000}"
export VM_BPS
source "$(dirname "$0")/../vm/config.sh"

MODE=cgroup
ID=""
OUT=""
CULPRIT_DELAY_SEC=20""
SIZE_MIB=650
RATE_MIB=4
REQ_RATE=10
BASELINE_SEC=20
OBSERVE_SEC=300
PIN_MIB=43
APP_PORT="$CANARY_PORT"   # start.sh가 이미 포워딩하는 포트를 앱 포트로 쓴다
IMAGE_TAR="$IMG_DIR/tg-gunicorn.tar"

while [ $# -gt 0 ]; do
    case "$1" in
        --mode) MODE="$2"; shift 2 ;;
        --id) ID="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        --size-mib) SIZE_MIB="$2"; shift 2 ;;
        --rate-mib) RATE_MIB="$2"; shift 2 ;;
        --req-rate) REQ_RATE="$2"; shift 2 ;;
        --baseline-sec) BASELINE_SEC="$2"; shift 2 ;;
        --observe-sec) OBSERVE_SEC="$2"; shift 2 ;;
        --pin-mib) PIN_MIB="$2"; shift 2 ;;
        *) echo "알 수 없는 옵션: $1" >&2; exit 2 ;;
    esac
done
for v in SIZE_MIB RATE_MIB REQ_RATE BASELINE_SEC OBSERVE_SEC PIN_MIB; do
    [[ "${!v}" =~ ^[0-9]+$ ]] || { echo "$v 는 0 이상의 정수여야 한다: ${!v}" >&2; exit 2; }
done
[ "$REQ_RATE" -ge 1 ] || { echo "--req-rate는 1 이상이어야 한다: $REQ_RATE" >&2; exit 2; }
[ "$OBSERVE_SEC" -gt 60 ] || { echo "--observe-sec는 60보다 커야 한다" >&2; exit 2; }
case "$MODE" in cgroup|process|worker) ;; *) echo "--mode는 cgroup, process, worker 중 하나" >&2; exit 2 ;; esac
ID="${ID:-$MODE-kill}"
[[ "$ID" =~ ^[A-Za-z0-9._-]+$ ]] || { echo "--id에는 영문, 숫자, . _ - 만 쓴다" >&2; exit 2; }
[ -f "$IMAGE_TAR" ] || { echo "앱 이미지가 없다: $IMAGE_TAR (lab/blast/build-image.sh 먼저)" >&2; exit 1; }

OUT="${OUT:-$TG_ROOT/results/blast/$(date +%Y%m%d)/$ID}"
if [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
    echo "결과 디렉터리가 비어 있지 않다: $OUT" >&2
    exit 2
fi
mkdir -p "$OUT"
log "결과 디렉터리: $OUT"

pids=()
cleanup() {
    for p in "${pids[@]}"; do kill -INT "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
}
trap 'cleanup; "$VM_DIR/stop.sh" --force >/dev/null 2>&1 || true' EXIT

vm_run() {
    local limit="$1"; shift
    timeout "$limit" ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" "$@"
}

make -C "$TG_ROOT" -s
if [ "$MODE" = worker ]; then
    # 정적 링크: WSL(24.04)에서 동적 링크로 빌드하면 VM(22.04)의 glibc에서 바로 실패한다(예비 실행에서 확인).
    gcc -O2 -Wall -static -o "$OUT/oracle_kill" "$TG_ROOT/lab/blast/oracle_kill.c"
fi

log "VM 시작"
"$VM_DIR/reset-run.sh" >&2
"$TG_ROOT/lab/collect/run_meta.sh" "$OUT" >/dev/null

python3 "$TG_ROOT/lab/collect/ssh_probe.py" --port "$SSH_PORT" --out "$OUT/ssh_probe.tsv" 2>"$OUT/probe.err" &
pids+=($!)

vm_scp "$TG_ROOT/build/glibc/tg-load" "$TG_ROOT/build/glibc/thrash-guard" \
    "$TG_ROOT/packaging/thrash-guard.service" "$IMAGE_TAR" /tmp/

# 앱 컨테이너. 데몬보다 먼저 띄워 "원래 돌던 서비스"로 둔다(데몬 시작 때 있던 cgroup은 유예를 받지 않는다).
log "앱 컨테이너 시작"
vm_run 180 'sudo docker load -q -i /tmp/tg-gunicorn.tar >/dev/null && rm -f /tmp/tg-gunicorn.tar'
vm_run 60 "sudo docker run -d -q --name app --restart=always -p $APP_PORT:8000 tg-gunicorn:1" >"$OUT/container_id.txt"
ready=0
for _ in $(seq 1 60); do
    if curl -s -m 2 "http://127.0.0.1:$APP_PORT/" >/dev/null 2>&1; then ready=1; break; fi
    sleep 1
done
[ "$ready" = 1 ] || { echo "앱이 응답하지 않는다" >&2; vm_run 30 'sudo docker logs app 2>&1 | tail -20' >&2 || true; exit 1; }

# 컨테이너 cgroup과 그 안의 프로세스(마스터 + 워커)를 기록한다.
vm_run 30 'bash -s' >"$OUT/procs_before.txt" <<'EOF'
cid=$(sudo docker inspect -f '{{.Id}}' app)
cg=/sys/fs/cgroup/system.slice/docker-$cid.scope
echo "cgroup=$cg"
echo "memory.current=$(cat $cg/memory.current)"
for p in $(cat $cg/cgroup.procs); do ps -o pid=,ppid=,rss=,args= -p "$p"; done
EOF
log "컨테이너 프로세스: $(grep -c gunicorn "$OUT/procs_before.txt") 개 (마스터 + 워커)"

if [ "$PIN_MIB" -gt 0 ]; then
    vm_run 30 "sudo systemd-run -q --unit=tg-pin /tmp/tg-load pin --size-mib $PIN_MIB --duration $((BASELINE_SEC + OBSERVE_SEC + 600))"
fi

# 데몬. 후보는 컨테이너 cgroup뿐이다(기본 이름 규칙). cgroup·process 모드는 실제 종료, worker 모드는 dry-run이며
# 감시기가 읽도록 로그를 tmpfs 파일에 쓴다(디스크를 거치지 않아 스래싱 중에도 바로 읽힌다).
if [ "$MODE" != worker ]; then
    DAEMON_FLAG=--no-dry-run
    DAEMON_LOG_CMD='sudo journalctl -u thrash-guard --no-pager -o cat 2>/dev/null'
    vm_run 30 'sudo install -d /etc/thrash-guard && sudo tee /etc/thrash-guard/thrash-guard.conf >/dev/null' <<EOF
target_parent = /sys/fs/cgroup/system.slice
target_match = docker-*.scope
kill_scope = $MODE
EOF
else
    DAEMON_FLAG=--dry-run
    DAEMON_LOG_CMD='sudo cat /dev/shm/tg.log'
    vm_run 30 'sudo install -d /etc/thrash-guard && sudo tee /etc/thrash-guard/thrash-guard.conf >/dev/null' <<'EOF'
target_parent = /sys/fs/cgroup/system.slice
target_match = docker-*.scope
kill_scope = process
log_path = /dev/shm/tg.log
EOF
    vm_scp "$OUT/oracle_kill" /tmp/
    vm_run 30 'sudo systemd-run -q --unit=tg-oracle -p OOMScoreAdjust=-1000 -p CPUWeight=1000 -p LimitMEMLOCK=infinity \
            /tmp/oracle_kill /dev/shm/tg.log /dev/shm/culprit.pid /dev/shm/oracle.txt'
    sleep 1
    vm_run 30 'systemctl is-active tg-oracle >/dev/null' \
        || { echo "감시기(tg-oracle)가 시작되지 않았다" >&2; vm_run 30 'sudo journalctl -u tg-oracle --no-pager | tail' >&2 || true; exit 1; }
fi
vm_run 60 "sudo bash -s -- $DAEMON_FLAG" <<'EOF'
set -e
install -m0755 /tmp/thrash-guard /usr/local/sbin/thrash-guard
sed "s/ --dry-run\$/ $1/" /tmp/thrash-guard.service > /etc/systemd/system/thrash-guard.service
systemctl daemon-reload
systemctl start thrash-guard
EOF
sleep 3
vm_run 30 'systemctl is-active thrash-guard >/dev/null' \
    || { echo "데몬이 시작되지 않았다" >&2; vm_run 30 'sudo journalctl -u thrash-guard --no-pager | tail -20' >&2 || true; exit 1; }

clock_offset_ns() {
    local t1 g t2
    t1="$(date +%s%N)"
    g="$(vm_run 30 'date +%s%N')"
    t2="$(date +%s%N)"
    echo $(( g - (t1 + t2) / 2 ))
}
OFFSET_NS="$(clock_offset_ns)"

python3 "$TG_ROOT/lab/collect/http_load.py" --port "$APP_PORT" --rate "$REQ_RATE" \
    --out "$OUT/requests.tsv" 2>"$OUT/http_load.err" &
LOAD_PID=$!
pids+=($LOAD_PID)

log "기준 구간 ${BASELINE_SEC}초"
sleep "$BASELINE_SEC"

EXPORT_START_NS="$(date +%s%N)"
log "무거운 요청 시작: ${SIZE_MIB} MiB, 초당 ${RATE_MIB} MiB"
# 컨테이너가 종료되면 이 연결은 끊김 신호 없이 멈출 수 있다(예비 실행). 관찰이 끝나기 전에 스스로 끝나도록
# 제한 시간을 관찰 시간보다 짧게 두어 결과가 항상 기록되게 한다(제한 시간 초과는 curl_rc=28).
(
    s="$(date +%s%N)"
    # set -e가 subshell에도 적용되므로 curl 실패로 subshell이 끝나지 않게 종료 코드를 따로 받는다.
    rc=0
    body="$(curl -s -m $((OBSERVE_SEC - 20)) \
        "http://127.0.0.1:$APP_PORT/export?size_mib=$SIZE_MIB&rate_mib=$RATE_MIB&hold_sec=$OBSERVE_SEC" 2>&1)" || rc=$?
    printf 'start_unix_ns\tend_unix_ns\tcurl_rc\tbody\n%s\t%s\t%s\t%s\n' "$s" "$(date +%s%N)" "$rc" "$body"
) >"$OUT/export.tsv" &
pids+=($!)
# worker·process 모드: 무거운 요청을 맡은 워커를 기록한다(worker는 감시기에도 알린다). 20초 뒤면 그 워커만 약 80 MiB 커져 있다.
if [ "$MODE" != cgroup ]; then
    sleep "$CULPRIT_DELAY_SEC"
    vm_run 30 'bash -s' >"$OUT/culprit.txt" <<'EOF'
cid=$(sudo docker inspect -f '{{.Id}}' app)
cg=/sys/fs/cgroup/system.slice/docker-$cid.scope
master=$(sudo docker inspect -f '{{.State.Pid}}' app)
for p in $(cat $cg/cgroup.procs); do ps -o pid=,ppid=,rss= -p "$p"; done >/tmp/procs.txt
cat /tmp/procs.txt
# 마스터의 자식(워커) 중 RSS가 가장 큰 것
pid=$(awk -v m="$master" '$2 == m {print $3, $1}' /tmp/procs.txt | sort -n | tail -1 | cut -d' ' -f2)
echo "culprit=$pid master=$master oracle=$(systemctl is-active tg-oracle)"
echo "$pid" | sudo tee /dev/shm/culprit.pid >/dev/null
EOF
    # 원인 워커를 못 찾으면 감시기가 아무것도 죽이지 못한 채 관찰 시간만 흘러가므로 여기서 멈춘다
    grep -Eq '^culprit=[0-9]+ ' "$OUT/culprit.txt" || { log "원인 워커 PID를 찾지 못했다"; exit 1; }
    log "원인 워커: $(grep culprit= "$OUT/culprit.txt")"
fi

MODE="$MODE" SIZE_MIB="$SIZE_MIB" RATE_MIB="$RATE_MIB" REQ_RATE="$REQ_RATE" BASELINE_SEC="$BASELINE_SEC" \
OBSERVE_SEC="$OBSERVE_SEC" PIN_MIB="$PIN_MIB" IO_IOPS="$VM_IOPS" IO_BPS="$VM_BPS" RUN_ID="$ID" \
EXPORT_START_NS="$EXPORT_START_NS" OFFSET_NS="$OFFSET_NS" python3 - "$OUT/run.json" <<'EOF'
import json, os, sys
e = os.environ
json.dump({
    "id": e["RUN_ID"], "mode": e["MODE"], "size_mib": int(e["SIZE_MIB"]), "rate_mib": int(e["RATE_MIB"]),
    "req_rate": int(e["REQ_RATE"]), "baseline_sec": int(e["BASELINE_SEC"]),
    "observe_sec": int(e["OBSERVE_SEC"]), "pin_mib": int(e["PIN_MIB"]),
    "io_limit": {"iops": int(e["IO_IOPS"]), "bytes_per_sec": int(e["IO_BPS"])},
    "app": {"image": "tg-gunicorn:1", "workers": 4, "worker_class": "sync", "timeout_sec": 600,
            "restart": "always"},
    "daemon": {"mode": "dry" if e["MODE"] == "worker" else "kill", "target_match": "docker-*.scope",
               "kill_scope": "cgroup" if e["MODE"] == "cgroup" else "process"},
    "export_start_unix_ns": int(e["EXPORT_START_NS"]), "guest_clock_offset_ns": int(e["OFFSET_NS"]),
}, open(sys.argv[1], "w"), ensure_ascii=False, indent=2)
EOF

if [ "$MODE" != cgroup ]; then
    log "관찰 $((OBSERVE_SEC - CULPRIT_DELAY_SEC))초"
    sleep $((OBSERVE_SEC - CULPRIT_DELAY_SEC))
else
    log "관찰 ${OBSERVE_SEC}초"
    sleep "$OBSERVE_SEC"
fi
kill -INT "$LOAD_PID" 2>/dev/null || true

# 데몬이 종료했다면 VM은 이미 돌아와 있다. 아니면 응답할 때까지 조금 기다린다.
reachable=0
for _ in $(seq 1 12); do
    if timeout 20 ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" true 2>/dev/null; then reachable=1; break; fi
    sleep 10
done
if [ "$reachable" = 1 ]; then
    log "로그 수집"
    fetch() {
        local name="$1" cmd="$2"
        if vm_run 60 "$cmd" >"$OUT/$name.tmp" 2>/dev/null; then
            mv "$OUT/$name.tmp" "$OUT/$name"
        else
            rm -f "$OUT/$name.tmp"
            echo "수집 실패: $name" >>"$OUT/fetch_failed.txt"
        fi
    }
    since=$(( EXPORT_START_NS / 1000000000 - BASELINE_SEC - 30 ))
    fetch daemon.log "$DAEMON_LOG_CMD"
    # 실행 끝의 시계 차이. 시작 값과 비교해 VM과 VM 밖 시계가 얼마나 벌어졌는지 남긴다(분석은 시작 값을 쓴다).
    echo "{\"start_ns\": $OFFSET_NS, \"end_ns\": $(clock_offset_ns 2>/dev/null || echo null)}" >"$OUT/clock_offset.json"
    [ "$MODE" != worker ] || fetch oracle.txt 'cat /dev/shm/oracle.txt 2>/dev/null; systemctl show tg-oracle -p ActiveState -p Result'
    fetch dmesg_oom.txt 'sudo dmesg | grep -a -i -E "out of memory|oom-kill|killed process" || true'
    fetch docker_events.txt "sudo docker events --since $since --until \$(date +%s) --filter container=app --format '{{.TimeNano}} {{.Action}}'"
    fetch app_logs.txt 'sudo docker logs -t app 2>&1 | tail -n 200'
    fetch app_state.txt "sudo docker inspect -f 'restart_count={{.RestartCount}} status={{.State.Status}} started_at={{.State.StartedAt}}' app"
    fetch procs_after.txt 'cid=$(sudo docker inspect -f "{{.Id}}" app); cg=/sys/fs/cgroup/system.slice/docker-$cid.scope; for p in $(cat $cg/cgroup.procs); do ps -o pid=,ppid=,rss=,args= -p "$p"; done'
else
    log "VM이 응답하지 않아 로그를 가져오지 못했다"
    echo "VM 무응답으로 로그 없음" >"$OUT/fetch_failed.txt"
fi

cleanup
pids=()
"$VM_DIR/stop.sh" --force >/dev/null 2>&1 || true

python3 "$TG_ROOT/lab/analyze/blast_analyze.py" "$OUT" >"$OUT/analysis.json" || true
python3 "$TG_ROOT/lab/analyze/blast_analyze.py" "$OUT" --text || true
log "완료: $OUT"
