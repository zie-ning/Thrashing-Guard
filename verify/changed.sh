#!/bin/bash
# VM 검증이 필요한지 정한다. 표준 출력에 run=true 또는 run=false를, 이유는 표준 오류에 쓴다. CI가 부른다.
#
#   사용법: verify/changed.sh <새 커밋> <비교할 커밋>
#
# 빌드한 데몬이나 서비스 설정이 달라졌거나, 검증 도구가 달라졌으면 필요하다. 문서와 주석만 바뀌면 필요 없다.
# 빌드에 실패하면 1로 끝난다. 비교하지 못했는데 생략하지 않기 위해서다.
set -uo pipefail
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
[ $# -eq 2 ] || { sed -n '4s/^# *//p' "$0" >&2; exit 2; }
g() { git -c safe.directory='*' -C "$REPO" "$@"; }
B=$(mktemp -d) || exit 1
trap 'rm -rf "${B:?}"' EXIT

# 검증 도구가 바뀌면 바뀐 도구가 도는지 이 PR에서 확인해야 한다. 시험 파일은 VM에서 쓰지 않는다
g diff --quiet "$2" "$1" -- verify .github/workflows/ci.yml ':!verify/test_*.py' ':!verify/fixtures'
case $? in
    0) ;;
    1) echo "검증 도구가 바뀌어 VM에서 검증한다" >&2; echo run=true; exit 0 ;;
    *) exit 1 ;;
esac

# 설치되는 데몬의 지문: 실행 파일과, 주석을 뺀 서비스 파일. 빌드 경로에 따라 바뀌는 build-id는 뺀다
fingerprint() { # <커밋> <이름>
    mkdir "$B/$2" && g archive "$1" src Makefile packaging | tar -x -C "$B/$2" && make -s -j2 -C "$B/$2" >&2 &&
    strip -R .note.gnu.build-id -o "$B/$2/daemon" "$B/$2/build/glibc/thrash-guard" &&
    grep -vE '^[[:space:]]*(#|$)' "$B/$2/packaging/thrash-guard.service" >"$B/$2/service" &&
    cat "$B/$2/daemon" "$B/$2/service" | sha256sum
}
NEW=$(fingerprint "$1" new) || { echo "새 코드를 빌드하지 못했다" >&2; exit 1; }
OLD=$(fingerprint "$2" old) || { echo "비교할 코드를 빌드하지 못했다" >&2; exit 1; }
if [ "$NEW" = "$OLD" ]; then
    echo "빌드한 데몬과 서비스 설정이 main과 같아 VM 검증을 생략한다" >&2; echo run=false
else
    echo "데몬이 바뀌어 VM에서 검증한다" >&2; echo run=true
fi
