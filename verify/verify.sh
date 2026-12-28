#!/bin/bash
# PR 하나를 VM에서 검증하고 결과를 댓글로 정리한다. 기준은 docs/validation/harness.md 4절에 있다. WSL에서 실행한다.
#
#   사용법: verify/verify.sh <PR 번호> [--post] [--force]
#     --post   결과를 PR 댓글로 올린다. 없으면 댓글 내용을 보여 주기만 한다
#     --force  데몬이 바뀌지 않았어도 검증한다 (run.sh 같은 검증 도구를 바꿨을 때)
#
# 종료 코드: 0 합격이나 생략, 10 불합격, 20 무효, 1 실행하지 못했다, 2 사용법
set -uo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
TG_DATA=${TG_DATA:-/mnt/c/thrash-guard-data}
HERE="$REPO/verify"
usage() { sed -n '4,6s/^# \{0,3\}//p' "$0" >&2; exit 2; }
die() { echo "검증하지 못했다: $*" >&2; exit 1; }

PR=${1:-}
[[ "$PR" =~ ^[0-9]+$ ]] || usage
shift
POST=0 FORCE=0
for a in "$@"; do
    case "$a" in --post) POST=1 ;; --force) FORCE=1 ;; *) usage ;; esac
done

GH=$(command -v gh || command -v gh.exe) || die "gh가 없다"
g() { git -c safe.directory='*' -C "$REPO" "$@"; }
gh_pr() { (cd "$REPO" && "$GH" pr "$@" </dev/null) | tr -d '\r'; }

# PR에 올라간 코드를 검증한다. 내 PC의 코드가 아니다
read -r HEAD_SHA BASE_TIP FORK < <(gh_pr view "$PR" --json headRefOid,baseRefOid,isCrossRepository \
    -q '.headRefOid + " " + .baseRefOid + " " + (.isCrossRepository | tostring)')
[ -n "${FORK:-}" ] || die "PR $PR을 찾을 수 없다"
# 빌드는 이 PC에서 PR의 Makefile로 한다. 남이 포크에서 올린 코드를 여기서 실행하지 않는다
[ "$FORK" = false ] || die "PR $PR은 포크에서 왔다. 코드를 직접 확인하기 전에는 이 PC에서 빌드하지 않는다"
g fetch -q origin "refs/pull/$PR/head" "$BASE_TIP" || die "커밋을 가져오지 못했다"
# 비교 대상은 PR이 갈라져 나온 main의 커밋이다. main에 나중에 들어온 변경을 이 PR의 것으로 보지 않는다
BASE_SHA=$(g merge-base "$BASE_TIP" "$HEAD_SHA") || die "main과 갈라진 지점을 찾지 못했다"

OUT="$TG_DATA/results/verify/$(date +%Y%m%d-%H%M%S)-pr$PR-${HEAD_SHA:0:7}"
mkdir -p "$OUT" || die "기록 폴더를 만들 수 없다: $OUT"
B=$(mktemp -d -p /dev/shm) || exit 1
trap 'rm -rf "${B:?}"' EXIT

# 설치되는 데몬의 지문: 실행 파일과, 주석을 뺀 서비스 파일. 빌드 경로에 따라 바뀌는 build-id는 뺀다
fingerprint() { # <커밋> <이름>
    mkdir "$B/$2" && g archive "$1" src Makefile packaging | tar -x -C "$B/$2" && make -s -j2 -C "$B/$2" >&2 &&
    strip -R .note.gnu.build-id -o "$B/$2/daemon" "$B/$2/build/glibc/thrash-guard" &&
    grep -vE '^[[:space:]]*(#|$)' "$B/$2/packaging/thrash-guard.service" >"$B/$2/service" &&
    cat "$B/$2/daemon" "$B/$2/service" | sha256sum
}
NEW=$(fingerprint "$HEAD_SHA" new 2>"$OUT/build.txt") || { cat "$OUT/build.txt" >&2; die "PR 코드를 빌드하지 못했다"; }
OLD=$(fingerprint "$BASE_SHA" old 2>>"$OUT/build.txt") || { cat "$OUT/build.txt" >&2; die "main 코드를 빌드하지 못해 비교할 수 없다"; }

if [ "$NEW" = "$OLD" ] && [ "$FORCE" = 0 ]; then
    printf '**VM 검증: 생략** (커밋 `%s`)\n\n빌드한 데몬과 서비스 설정이 `main`과 같아 VM에서 돌리지 않았습니다.\n' "${HEAD_SHA:0:7}" >"$OUT/comment.md"
    RC=0
else
    python3 "$HERE/report.py" --pr "$PR" --head "$HEAD_SHA" --base "$BASE_SHA" --out "$OUT" \
        --history "$TG_DATA/results/verify/history.jsonl"
    RC=$?
    case "$RC" in 0|10|20) ;; *) die "실행이나 판정이 중단됐다 (기록: $OUT)" ;; esac
fi

echo; cat "$OUT/comment.md"; echo
echo "기록: $OUT"
if [ "$POST" = 1 ]; then
    # 검증하는 동안 새 커밋이 올라왔으면 이 결과는 PR의 현재 코드에 대한 것이 아니다
    [ "$(gh_pr view "$PR" --json headRefOid -q .headRefOid)" = "$HEAD_SHA" ] || die "PR에 새 커밋이 올라왔다. 댓글을 올리지 않았다"
    (cd "$REPO" && "$GH" pr comment "$PR" --body-file - <"$OUT/comment.md") || die "댓글을 올리지 못했다"
fi
exit "$RC"
