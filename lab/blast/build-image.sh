#!/bin/bash
# 피해 범위 실험용 앱 이미지를 VM 안에서 한 번 빌드해 tar로 저장한다.
#
# VM은 실행마다 기준 이미지로 돌아가므로, 빌드한 이미지는 lab/vm/images/tg-gunicorn.tar(커밋하지 않음)에
# 두고 실행 때마다 docker load로 불러온다. 빌드에는 Docker Hub의 python:3.12-slim과 PyPI의
# gunicorn==23.0.0을 내려받는다.
#
# 사용법: lab/blast/build-image.sh
set -euo pipefail
source "$(dirname "$0")/../vm/config.sh"

APP_DIR="$TG_ROOT/lab/blast/app"
OUT_TAR="$IMG_DIR/tg-gunicorn.tar"

trap '"$VM_DIR/stop.sh" --force >/dev/null 2>&1 || true' EXIT

log "VM 시작(디스크 제한 없음)"
"$VM_DIR/reset-run.sh" --no-throttle >&2

vm_ssh 'rm -rf /tmp/app && mkdir -p /tmp/app'
vm_scp "$APP_DIR/Dockerfile" "$APP_DIR/app.py" /tmp/app/
log "이미지 빌드"
vm_ssh 'sudo docker build -q -t tg-gunicorn:1 /tmp/app && sudo docker save tg-gunicorn:1 -o /tmp/tg-gunicorn.tar && sudo chmod 644 /tmp/tg-gunicorn.tar'
vm_ssh 'sudo docker image inspect tg-gunicorn:1 --format "{{.Id}} {{.Size}}"'

scp -i "$SSH_KEY" -P "$SSH_PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
    "$VM_USER@127.0.0.1:/tmp/tg-gunicorn.tar" "$OUT_TAR.tmp"
mv "$OUT_TAR.tmp" "$OUT_TAR" # 전송이 끊겨 잘린 파일이 run.sh의 존재 검사를 통과하지 않게 한다
log "저장: $OUT_TAR ($(du -h "$OUT_TAR" | cut -f1))"
