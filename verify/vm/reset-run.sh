#!/bin/bash
# 기준 이미지 위에 일회용 디스크를 새로 만들어 VM을 켠다. 이전 실행의 변화는 남지 않는다.
set -euo pipefail
source "$(dirname "$0")/config.sh"
[ -f "$BASE_IMG" ] || { echo "기준 이미지가 없다: $BASE_IMG (build-base.sh로 만든다)" >&2; exit 1; }
"$VM_DIR/stop.sh"
mkdir -p "$RUN_DIR"
rm -f "$RUN_DIR/run.qcow2"
qemu-img create -q -f qcow2 -F qcow2 -b "$BASE_IMG" "$RUN_DIR/run.qcow2"
start_vm "$RUN_DIR/run.qcow2"
wait_ssh 180
