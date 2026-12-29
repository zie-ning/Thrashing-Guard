#!/bin/bash
# GitHub 서버에서 쓸 기준 이미지를 만든다. 로컬 기준 이미지와 같은 Ubuntu 이미지에 같은 패키지를 넣는다.
# 결과는 IMG_DIR에 남기고 CI가 캐시한다. 이 파일이나 config.sh가 바뀌면 다시 만든다.
set -euo pipefail
source "$(dirname "$0")/config.sh"

# 로컬 기준 이미지의 원본과 같은 파일이다. 날짜를 고정해야 받을 때마다 달라지지 않는다.
URL=https://cloud-images.ubuntu.com/releases/jammy/release-20261106/ubuntu-22.04-server-cloudimg-amd64.img
SHA256=f77bc6d59cb8deaa9657095736b5f5003f7705b47055f01823459715c967de6a
SEED_PORT=8000   # cloud-init 설정을 건네는 임시 HTTP 서버
export VM_IOPS=0 VM_BPS=0   # 만드는 동안은 디스크 속도를 제한하지 않는다

vm_running && { echo "이미 켜져 있는 VM이 있다" >&2; exit 1; }
mkdir -p "$IMG_DIR" "$RUN_DIR"
W=$(mktemp -d)
HTTP=""
cleanup() {
    [ -z "$HTTP" ] || kill "$HTTP" 2>/dev/null || true
    "$VM_DIR/stop.sh" || true
    rm -rf "${W:?}"
}
trap cleanup EXIT

log "Ubuntu 이미지 받기"
curl -fsSL --retry 3 --max-time 600 -o "$W/cloud.img" "$URL"
echo "$SHA256  $W/cloud.img" | sha256sum -c --quiet
qemu-img create -q -f qcow2 -F qcow2 -b "$W/cloud.img" "$W/build.qcow2" 10G

rm -f "$SSH_KEY" "$SSH_KEY.pub"
ssh-keygen -q -t ed25519 -N "" -C tg-vm -f "$SSH_KEY"
mkdir "$W/seed"
printf 'instance-id: tg-base\nlocal-hostname: tg-vm\n' >"$W/seed/meta-data"
: >"$W/seed/vendor-data"
cat >"$W/seed/user-data" <<EOF
#cloud-config
users:
  - name: $VM_USER
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - $(cat "$SSH_KEY.pub")
ssh_pwauth: false
EOF
python3 -m http.server "$SEED_PORT" --bind 127.0.0.1 --directory "$W/seed" >/dev/null 2>&1 &
HTTP=$!

log "첫 부팅"
start_vm "$W/build.qcow2" -smbios "type=1,serial=ds=nocloud-net;s=http://10.0.2.2:$SEED_PORT/"
wait_ssh 300
vm_ssh 'cloud-init status --wait' || true

log "커널과 Docker 설치"
vm_ssh 'sudo bash -s' >"$W/provision.log" 2>&1 <<'S' || { tail -40 "$W/provision.log" >&2; exit 1; }
set -euxo pipefail
export DEBIAN_FRONTEND=noninteractive
# 실험 도중 디스크와 메모리를 쓰는 자동 업데이트를 끈다
systemctl disable --now apt-daily.timer apt-daily-upgrade.timer unattended-upgrades.service || true
for _ in $(seq 1 60); do
    systemctl is-active --quiet apt-daily.service apt-daily-upgrade.service || break
    sleep 5
done
apt-get update
# Docker는 쓰지 않지만 메모리를 차지한다. 로컬 VM과 남는 메모리를 맞추려고 설치한다
apt-get install -y --no-install-recommends linux-image-virtual-hwe-22.04 docker.io </dev/null
apt-get clean
touch /etc/cloud/cloud-init.disabled
S
vm_ssh 'sudo systemctl poweroff' || true
wait_until 120 vm_stopped

log "새 커널로 부팅 확인"
start_vm "$W/build.qcow2"
wait_ssh 180
vm_ssh 'uname -r; free -m; systemctl is-active docker; cat /proc/pressure/memory /sys/kernel/mm/lru_gen/enabled' |
    tee "$IMG_DIR/base-info.txt"
grep -q '^6\.8\.' "$IMG_DIR/base-info.txt" || { echo "6.8 커널이 아니다" >&2; exit 1; }
vm_ssh 'sudo fstrim /; sudo systemctl poweroff' || true
wait_until 120 vm_stopped

log "기준 이미지로 변환"
qemu-img convert -O qcow2 "$W/build.qcow2" "$BASE_IMG"
ls -lh "$BASE_IMG"
