#!/bin/bash
# GitHub 서버에 QEMU를 설치하고 KVM(하드웨어 가속)을 쓸 수 있게 한다.
set -euo pipefail
[ -e /dev/kvm ] || { echo "이 서버에는 KVM이 없다" >&2; exit 1; }
sudo chmod 666 /dev/kvm
sudo apt-get update -q
sudo apt-get install -y -q --no-install-recommends qemu-system-x86 qemu-utils
lscpu | grep 'Model name'
