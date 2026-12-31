#!/bin/bash
# VM에서 스래싱을 한 번 일으키고 기록을 모은다. 합격인지는 정하지 않는다(judge.py가 한다).
# 시나리오와 기준은 docs/validation/harness.md 4절에 있다. CI와 WSL에서 실행한다.
#
#   사용법: verify/run.sh <single|group> [옵션]
#     --ref REF        검증할 커밋 (기본 HEAD). 커밋하지 않은 변경은 들어가지 않는다
#     --bin FILE       새로 빌드하지 않고 이 실행 파일을 검증한다. 릴리스에 올릴 파일을 확인할 때 쓴다
#     --out DIR        기록 폴더 (기본 <보관 폴더>/results/verify/<시각>-<커밋>-<시나리오>)
#     --daemon MODE    kill(기본) | dry(종료하지 않는다. 고장 난 데몬이 불합격으로 나오는지 볼 때만 쓴다)
#     --hog-mib N      원인이 늘릴 메모리 (기본 430)
#
# VM 이미지와 VM을 켜고 끄는 스크립트는 저장소 밖 보관 폴더(TG_DATA)에 있다. GitHub 서버에서는
# TG_VM_LIB=verify/vm으로 저장소 안의 스크립트를 쓴다.
# 종료 코드: 0 기록을 모았다, 1 실행하지 못했다, 2 사용법
set -uo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
TG_DATA=${TG_DATA:-/mnt/c/thrash-guard-data}
TG_VM_LIB=${TG_VM_LIB:-$TG_DATA/lab/vm}
HERE="$REPO/verify"

SCENARIO=${1:-}
case "$SCENARIO" in single|group) shift ;; *) sed -n '5,10s/^# \{0,3\}//p' "$0" >&2; exit 2 ;; esac
REF=HEAD BIN="" OUT="" DAEMON=kill HOG_MIB=430
while [ $# -gt 0 ]; do
    [ $# -ge 2 ] || { echo "값이 없는 옵션: $1" >&2; exit 2; }
    case "$1" in
        --ref) REF=$2 ;;
        --bin) BIN=$(realpath -e -- "$2") || exit 2 ;;
        --out) OUT=$2 ;;
        --daemon) DAEMON=$2 ;;
        --hog-mib) HOG_MIB=$2 ;;
        *) echo "알 수 없는 옵션: $1" >&2; exit 2 ;;
    esac
    shift 2
done
case "$DAEMON" in kill) FLAG=--no-dry-run ;; dry) FLAG=--dry-run ;; *) echo "--daemon은 kill이나 dry다" >&2; exit 2 ;; esac
[[ "$HOG_MIB" =~ ^[0-9]+$ ]] || { echo "--hog-mib는 정수다: $HOG_MIB" >&2; exit 2; }

# 부하 조건. 고정 43 + 이웃 110 x 2 + 원인 430 = 693 MiB는 종료하지 않으면 스래싱이 5분 넘게 이어진
# 효과 검증의 부하(43 + 650)와 같은 양이다. 더 크면 커널 OOM killer가 일찍 끝낸다.
PIN_MIB=43 SIDE_MIB=110 RATE_MIB=4
GROW_SEC=$((HOG_MIB / RATE_MIB))
HOG_SEC=$((GROW_SEC + 180))   # 종료되지 않으면 스스로 끝나 VM이 돌아온다. 그래야 기록을 가져올 수 있다
AFTER_SEC=45                  # 종료 뒤 지켜보는 시간. judge.py는 30초 뒤부터 본다

export VM_IOPS=3000 VM_BPS=10900000   # 효과 검증과 같은 디스크 상한
source "$TG_VM_LIB/config.sh" || { echo "VM 설정이 없다: $TG_VM_LIB" >&2; exit 1; }
die() { echo "실행 실패: $*" >&2; exit 1; }
vm() { timeout "${T:-20}" ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" "$@"; }

# reset-run.sh는 켜져 있는 VM을 강제로 끈다. 다른 실험이 쓰고 있으면 건드리지 않는다
if python3 "$VM_DIR/qmp.py" status "$QMP_PORT" >/dev/null 2>&1; then
    die "이미 켜져 있는 VM이 있다. 그 실험이 끝난 뒤 다시 실행한다"
fi

g() { git -c safe.directory='*' -C "$REPO" "$@"; }
COMMIT=$(g rev-parse --verify "$REF^{commit}") || die "커밋을 찾을 수 없다: $REF"
START=$(date +%s)
OUT=${OUT:-$TG_DATA/results/verify/$(date +%Y%m%d-%H%M%S)-${COMMIT:0:7}-$SCENARIO}
[ -z "$(ls -A "$OUT" 2>/dev/null)" ] || die "기록 폴더가 비어 있지 않다: $OUT"
mkdir -p "$OUT" || die "기록 폴더를 만들 수 없다: $OUT"

log "빌드: ${COMMIT:0:7}"
B=$(mktemp -d) || exit 1
VM_STARTED=0
cleanup() {
    [ "$VM_STARTED" = 0 ] || "$VM_DIR/stop.sh" --force >/dev/null 2>&1
    rm -rf "${B:?}"
}
trap cleanup EXIT
{ g archive "$COMMIT" src Makefile packaging | tar -x -C "$B" &&
  if [ -n "$BIN" ]; then install -D -m0755 "$BIN" "$B/build/glibc/thrash-guard"; else make -s -j4 -C "$B"; fi &&
  gcc -O2 -D_GNU_SOURCE -static -o "$B/tg-load" "$HERE/load.c" &&
  gcc -O2 -static -o "$B/psirec" "$HERE/psirec.c"; } >"$OUT/build.txt" 2>&1 || { cat "$OUT/build.txt" >&2; die "빌드"; }

# 비교할 main이 프로세스 단위로 바뀌기 전의 코드면 옛 설정이 필요하다
if grep -q '"protect_match"' "$B/src/daemon/config.c"; then
    CONF='log_path = /dev/shm/tg.log\n'
else
    CONF='target_parent = /sys/fs/cgroup/tgverify\ntarget_match = docker-*.scope\nlog_path = /dev/shm/tg.log\n'
fi

VM_STARTED=1
"$VM_DIR/reset-run.sh" >"$OUT/vm.txt" 2>&1 || { cat "$OUT/vm.txt" >&2; die "VM 시작"; }
vm_scp "$B"/{build/glibc/thrash-guard,packaging/thrash-guard.service,tg-load,psirec} /tmp/ || die "VM으로 복사"
BOOT_SEC=$(($(date +%s) - START))

log "준비: $SCENARIO, 데몬 $DAEMON, 원인 ${HOG_MIB} MiB"
T=120 vm "sudo bash -s $SCENARIO $FLAG $HOG_MIB $RATE_MIB $HOG_SEC $SIDE_MIB $PIN_MIB '$CONF'" >"$OUT/setup.txt" 2>&1 <<'S' || { cat "$OUT/setup.txt" >&2; die "준비"; }
set -e
SCENARIO=$1 FLAG=$2 HOG_MIB=$3 RATE_MIB=$4 HOG_SEC=$5 SIDE_MIB=$6 PIN_MIB=$7 CONF=$8
P=/sys/fs/cgroup/tgverify
uname -r
grep MemTotal /proc/meminfo
mkdir $P; echo +memory >$P/cgroup.subtree_control
mkdir $P/docker-{hog,app,guard}.scope
# group: 함께 종료하라고 표시한 묶음이다. 데몬은 cgroup을 통째로 종료해야 한다
if [ $SCENARIO = group ]; then echo 1 >$P/docker-hog.scope/memory.oom.group; fi

install -m0755 /tmp/thrash-guard /usr/local/sbin/
mkdir -p /etc/thrash-guard
printf "$CONF" >/etc/thrash-guard/thrash-guard.conf
sed -E "s/ --(no-)?dry-run\$/ $FLAG/" /tmp/thrash-guard.service >/etc/systemd/system/thrash-guard.service
grep -q -- " $FLAG\$" /etc/systemd/system/thrash-guard.service
systemctl daemon-reload; systemctl start thrash-guard; sleep 2; systemctl is-active thrash-guard
D=$(systemctl show -p MainPID --value thrash-guard); tr '\0' ' ' </proc/$D/cmdline; echo
systemd-run -q --unit=tg-psirec /tmp/psirec /dev/shm/psi.tsv 0 $D /sys/fs/cgroup/system.slice/thrash-guard.service/cpu.stat
systemd-run -q --unit=tg-pin /tmp/tg-load pin --size-mib $PIN_MIB --duration 1500

cat >/tmp/side.sh <<H
#!/bin/sh
echo \$\$ >$P/docker-\$1.scope/cgroup.procs || exit 1
echo \$2 >/proc/self/oom_score_adj || exit 1
exec /tmp/tg-load pin --size-mib $SIDE_MIB --duration 1500
H
# single: 메인은 보호하고, 원인은 그 자식으로 띄우며 보호를 푼다
# group: 원인과 함께 종료돼야 할 작은 프로세스(sleep)를 하나 둔다. 원인만 종료하면 sleep이 남아 드러난다
LOAD="/tmp/tg-load anon --size-mib $HOG_MIB --rate-mib $RATE_MIB --duration $HOG_SEC"
cat >/tmp/hog.sh <<H
#!/bin/sh
echo \$\$ >$P/docker-hog.scope/cgroup.procs || exit 1
if [ $SCENARIO = group ]; then sleep 100000 & exec $LOAD; fi
echo -1000 >/proc/\$\$/oom_score_adj
/bin/sh -c 'echo 0 >/proc/\$\$/oom_score_adj; exec $LOAD' &
while :; do sleep 1000; done
H
systemd-run -q --unit=tg-app /bin/sh /tmp/side.sh app 0
systemd-run -q --unit=tg-guard /bin/sh /tmp/side.sh guard -1000
sleep 5
systemd-run -q --unit=tg-hog /bin/sh /tmp/hog.sh
sleep 2
for c in hog app guard; do for p in $(cat $P/docker-$c.scope/cgroup.procs); do
    echo "proc $c $p $(cat /proc/$p/comm) adj=$(cat /proc/$p/oom_score_adj) ppid=$(awk '/^PPid/{print $2}' /proc/$p/status)"
done; done
systemctl is-active tg-psirec tg-pin tg-app tg-guard tg-hog
S

log "메모리가 차기를 기다린다 (약 ${GROW_SEC}초)"
LOAD_START=$(date +%s)
DEADLINE=$((LOAD_START + HOG_SEC + 15))
SEEN=0
while [ "$(date +%s)" -lt "$DEADLINE" ]; do
    r=$(T=8 vm 'sudo grep -c "judge kill .*dry_run=0 result=0" /dev/shm/tg.log; sudo dmesg | grep -c "Out of memory"' 2>/dev/null | tr '\n' ' ')
    # 스래싱 중에는 응답이 없거나 도중에 끊긴다. 값이 둘 다 온 경우만 본다
    if [[ "$r" =~ ^[0-9]+\ [0-9]+\ $ ]] && [ "$r" != "0 0 " ]; then
        log "종료 확인 (데몬 / 커널 OOM: $r)"
        SEEN=$(($(date +%s) - LOAD_START)); sleep "$AFTER_SEC"; break
    fi
    sleep 5
done

log "기록 수집"
UP=0
for _ in $(seq 1 30); do T=15 vm true 2>/dev/null && { UP=1; break; }; sleep 5; done
[ "$UP" = 1 ] || die "VM이 응답하지 않아 기록을 가져오지 못했다"
T=60 vm 'P=/sys/fs/cgroup/tgverify
for c in hog app guard; do echo "끝 $c: $(for p in $(cat $P/docker-$c.scope/cgroup.procs); do echo -n "$p($(cat /proc/$p/comm)) "; done)"; done
echo "데몬 $(systemctl is-active thrash-guard) 재시작 $(systemctl show -p NRestarts --value thrash-guard)"
grep MemAvailable /proc/meminfo
sudo dmesg | grep "Out of memory" || echo "OOM 없음"
sudo systemctl stop thrash-guard tg-psirec' >"$OUT/end.txt" 2>&1 || die "끝 상태를 가져오지 못했다"
for f in tg.log psi.tsv; do T=60 vm "sudo cat /dev/shm/$f" >"$OUT/$f" || die "$f을 가져오지 못했다"; done

python3 - "$OUT/run.json" "$COMMIT" "$SCENARIO" "$DAEMON" "$HOG_MIB" "$BOOT_SEC" "$SEEN" "$(($(date +%s) - START))" <<'EOF'
import json, os, sys, time
out, commit, scenario, daemon, hog, boot, seen, total = sys.argv[1:]
json.dump({"time": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "commit": commit, "scenario": scenario, "daemon": daemon,
           "hog_mib": int(hog), "vm": {"mem_mb": int(os.environ.get("VM_MEM_MB", 1024)), "cpus": int(os.environ.get("VM_CPUS", 2)),
           "iops": int(os.environ["VM_IOPS"]), "bps": int(os.environ["VM_BPS"])},
           "boot_sec": int(boot), "stopped_after_sec": int(seen) or None, "total_sec": int(total)},
          open(sys.argv[1], "w"), ensure_ascii=False, indent=2)
EOF
log "완료: $(($(date +%s) - START))초"
echo "$OUT"
