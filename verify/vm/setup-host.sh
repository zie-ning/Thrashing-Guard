#!/bin/bash
# GitHub 서버에 QEMU를 설치하고 KVM(하드웨어 가속)을 쓸 수 있게 한다.
# 받은 설치 파일은 IMG_DIR에 남겨 이미지와 함께 캐시한다. 배포 서버가 느려 설치에 8분 넘게 걸린 적이 있다.
set -euo pipefail
source "$(dirname "$0")/config.sh"
[ -e /dev/kvm ] || { echo "이 서버에는 KVM이 없다" >&2; exit 1; }
sudo chmod 666 /dev/kvm

DEBS=$IMG_DIR/debs
install() { sudo apt-get install -y -q --no-install-recommends "$@"; }
if ls "$DEBS"/*.deb >/dev/null 2>&1 && install "$DEBS"/*.deb; then
    echo "캐시한 설치 파일을 썼다"
else
    # 캐시가 없거나, 서버 이미지가 바뀌어 캐시한 파일이 맞지 않는다
    mkdir -p "$DEBS/partial"
    sudo apt-get update -q
    install -o Dir::Cache::archives="$DEBS" -o APT::Keep-Downloaded-Packages=true qemu-system-x86 qemu-utils
    sudo rm -rf "$DEBS/partial" "$DEBS/lock"
    sudo chown -R "$(id -u):$(id -g)" "$DEBS"
fi
lscpu | grep 'Model name'
