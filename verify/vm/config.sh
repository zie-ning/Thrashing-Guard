#!/bin/bash
# GitHub 서버(Linux, KVM)에서 실험용 VM을 켜는 설정과 함수. 로컬 VM(Windows QEMU)과 이름을 맞춰
# verify/run.sh가 어느 쪽이든 같은 방법으로 쓴다. VM 사양과 디스크 상한도 로컬과 같다.

VM_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
IMG_DIR=${IMG_DIR:-$HOME/tg-vm}          # 기준 이미지와 접속 키. CI가 통째로 캐시한다
RUN_DIR=${RUN_DIR:-${TMPDIR:-/tmp}/tg-vm-run}   # 실행마다 새로 만드는 디스크와 로그
BASE_IMG=$IMG_DIR/base-jammy-hwe.qcow2

VM_MEM_MB=${VM_MEM_MB:-1024}
VM_CPUS=${VM_CPUS:-2}
VM_IOPS=${VM_IOPS:-3000}
VM_BPS=${VM_BPS:-10900000}

# 모두 127.0.0.1에만 연다
SSH_PORT=${SSH_PORT:-2222}
QMP_PORT=${QMP_PORT:-4444}

VM_USER=tg
SSH_KEY=$IMG_DIR/ssh_key   # 이 서버 안의 일회용 VM에만 쓰는 키다
SSH_COMMON=(-i "$SSH_KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
            -o ConnectTimeout=5)
SSH_OPTS=("${SSH_COMMON[@]}" -p "$SSH_PORT")

log() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*" >&2; }
vm_ssh() { ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" "$@"; }
vm_scp() { scp "${SSH_COMMON[@]}" -P "$SSH_PORT" "${@:1:$#-1}" "$VM_USER@127.0.0.1:${*: -1}"; }
vm_running() { python3 "$VM_DIR/qmp.py" status "$QMP_PORT" >/dev/null 2>&1; }

# 최대 <초>만큼 조건을 기다린다. 사용법: wait_until <초> <명령...>
wait_until() {
    local end=$((SECONDS + $1)); shift
    until "$@" >/dev/null 2>&1; do
        [ "$SECONDS" -lt "$end" ] || return 1
        sleep 1
    done
}
vm_stopped() { ! vm_running; }

# VM을 켠다. 사용법: start_vm <디스크> [QEMU 옵션...]
start_vm() {
    local disk=$1; shift
    mkdir -p "$RUN_DIR"
    setsid nohup qemu-system-x86_64 -name tg-vm -machine q35 -accel kvm -cpu host -no-reboot \
        -m "$VM_MEM_MB" -smp "$VM_CPUS" \
        -drive "file=$disk,if=none,id=d0,format=qcow2,discard=unmap,throttling.iops-total=$VM_IOPS,throttling.bps-total=$VM_BPS" \
        -device virtio-blk-pci,drive=d0 \
        -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22" -device virtio-net-pci,netdev=n0 \
        -display none -serial "file:$RUN_DIR/serial.log" -qmp "tcp:127.0.0.1:$QMP_PORT,server,wait=off" \
        "$@" >"$RUN_DIR/qemu.log" 2>&1 </dev/null &
    wait_until 10 vm_running || { echo "QEMU가 켜지지 않았다:" >&2; cat "$RUN_DIR/qemu.log" >&2; return 1; }
}

wait_ssh() {
    wait_until "$1" vm_ssh true && return
    echo "SSH 접속 실패. 콘솔의 마지막 부분:" >&2
    tail -30 "$RUN_DIR/serial.log" >&2
    return 1
}
