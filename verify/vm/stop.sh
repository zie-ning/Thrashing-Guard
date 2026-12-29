#!/bin/bash
# VM을 바로 끈다. 스래싱으로 멈춘 VM도 꺼진다. run.sh가 부르는 --force는 로컬 VM과 맞춘 것으로 의미가 없다.
source "$(dirname "$0")/config.sh"
vm_running || exit 0
python3 "$VM_DIR/qmp.py" quit "$QMP_PORT" >/dev/null 2>&1
wait_until 10 vm_stopped || { echo "QEMU가 종료되지 않는다" >&2; exit 1; }
