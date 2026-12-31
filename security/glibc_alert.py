#!/usr/bin/env python3
"""릴리스한 데몬에 정적 링크된 glibc의 취약점을 OSV에서 조회한다. CI가 부른다.

  glibc_alert.py scan
      최신 릴리스를 조회한다. 수정판이 없는 high 이상은 이슈로 알린다. 수정판이 새로 나왔으면
      tag=<새로 만들 버전>, fixes=<공지 번호들>을 표준 출력에 쓴다. 릴리스할 것이 없으면 아무것도 쓰지 않는다.
  glibc_alert.py check --version 버전
      그 버전에 이미 수정판이 나온 취약점이 있으면 1로 끝난다. 릴리스에 올리기 전에 확인한다.
  glibc_alert.py failed --tag 버전 --fixes "공지 번호들"
      수정판으로 릴리스하지 못했다고 이슈로 알린다. 성공하면 GitHub이 릴리스 메일을 보내므로 이슈를 만들지 않는다.

- 알린 번호는 이슈 본문의 표식에 남긴다. 닫힌 이슈까지 확인하므로 같은 번호를 다시 알리지 않는다.
- 조회에 실패하면 "취약점 없음"으로 여기지 않고 오류로 끝난다.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import urllib.request

ECOSYSTEM = "Ubuntu:24.04:LTS"   # release.yml의 runs-on과 같은 Ubuntu 버전
# 수정판이 있다는 것을 이미 아는 버전과 공지. OSV의 형식이 바뀌어 늘 "없음"이 나오는 고장을 잡는다
CANARY = ("2.39-0ubuntu8.3", "USN-7259-1")
# 수정판이 없을 때 알리지 않는 심각도. 등급이 아직 없는 것은 놓치지 않도록 알린다
QUIET = {"negligible", "low", "medium"}
LABEL = "glibc-security"
ASSET = "thrash-guard-glibc-"
MARK = re.compile(r"<!-- glibc-alert: (.*?) -->")


def query(version):
    """glibc의 이 버전에 해당하는 취약점 목록. USN(수정 공지)과 CVE가 섞여 있다."""
    vulns, token = [], None
    while True:
        body = {"version": version, "package": {"name": "glibc", "ecosystem": ECOSYSTEM}}
        if token:
            body["page_token"] = token
        req = urllib.request.Request("https://api.osv.dev/v1/query", json.dumps(body).encode(),
                                     {"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=60) as res:
            page = json.load(res)
        vulns += [v for v in page.get("vulns", []) if "withdrawn" not in v]
        token = page.get("next_page_token")
        if not token:
            return vulns


def fixes_of(vulns):
    return {v["id"]: v for v in vulns if v["id"].startswith("USN-")}


def lookup(version):
    if CANARY[1] not in fixes_of(query(CANARY[0])):
        sys.exit(f"OSV가 이미 아는 공지({CANARY[1]})를 답하지 않는다. 조회 방법이 바뀌었는지 확인한다")
    return query(version)


def cve(vuln):
    return vuln["id"].removeprefix("UBUNTU-")


def severity(vuln):
    return next((s["score"] for s in vuln.get("severity") or [] if s.get("type") == "Ubuntu"), "미정")


def unfixed(vulns):
    """수정판이 없고 심각도가 high 이상이거나 아직 정해지지 않은 CVE"""
    covered = {name for v in fixes_of(vulns).values() for name in v.get("upstream") or []}
    return [v for v in vulns if not v["id"].startswith("USN-")
            and v["id"] not in covered and cve(v) not in covered and severity(v) not in QUIET]


def current(releases):
    """최신 릴리스의 태그와 거기에 든 glibc 버전"""
    releases = [r for r in releases if not r["draft"] and not r["prerelease"]]
    if not releases:
        return None
    # 같은 커밋에서 다시 릴리스하면 created_at이 같으므로 published_at으로 고른다
    last = max(releases, key=lambda r: r["published_at"])
    for a in last["assets"]:
        if a["name"].startswith(ASSET):
            return last["tag_name"], a["name"].removeprefix(ASSET)
    sys.exit(f"릴리스 {last['tag_name']}에 {ASSET}<버전> 파일이 없다")


def next_tag(tag, taken):
    """v0.1.0 다음은 v0.1.1이다. 이미 있는 태그는 건너뛴다."""
    m = re.fullmatch(r"v(\d+)\.(\d+)\.(\d+)", tag)
    if not m:
        sys.exit(f"태그가 v1.2.3 형태가 아니라 다음 버전을 정할 수 없다: {tag}")
    major, minor, patch = map(int, m.groups())
    while True:
        patch += 1
        if f"v{major}.{minor}.{patch}" not in taken:
            return f"v{major}.{minor}.{patch}"


def alerted(bodies):
    return {name for body in bodies for mark in MARK.findall(body or "") for name in mark.split()}


def gh(*args, stdin=None):
    return subprocess.run(["gh", *args], input=stdin, stdout=subprocess.PIPE, check=True, encoding="utf-8").stdout


def create_issue(title, body, names):
    gh("label", "create", LABEL, "--force", "--description", "데몬에 정적 링크된 glibc의 취약점")
    gh("issue", "create", "--title", title, "--label", LABEL, "--body-file", "-",
       stdin=f"{body}\n<!-- glibc-alert: {' '.join(names)} -->\n")


def unfixed_issue(tag, version, vulns):
    rows = "".join(f"| [{cve(v)}](https://ubuntu.com/security/{cve(v)}) | {severity(v)} |\n" for v in vulns)
    return (f"glibc: 수정판이 없는 취약점 {len(vulns)}건",
            f"릴리스 `{tag}`에 든 glibc `{version}`의 취약점입니다. **아직 수정판이 없어 다시 빌드해도 고쳐지지 않습니다.**\n\n"
            f"| CVE | Ubuntu 심각도 |\n|---|---|\n{rows}\n"
            "데몬이 문제의 기능을 쓰는지 확인하고, 영향이 있으면 수정판이 나올 때까지 데몬을 멈출지 정합니다. "
            "수정판이 나오면 새 버전을 자동으로 릴리스합니다.\n")


def failed_issue(tag, names, run_url):
    links = "\n".join(f"- [{n}](https://ubuntu.com/security/notices/{n})" for n in names)
    return (f"glibc: 수정판이 나왔지만 {tag}을 릴리스하지 못했습니다",
            f"glibc 보안 수정판이 나왔지만 빌드나 검증에 실패해 `{tag}`을 릴리스하지 않았습니다. 저절로 다시 시도하지 않습니다.\n\n"
            f"{links}\n\n[실행 기록]({run_url})에서 원인을 확인하고 실패한 작업만 다시 실행합니다.\n")


def scan():
    found = current(json.loads(gh("api", "repos/{owner}/{repo}/releases?per_page=100")))
    if found is None:
        print("릴리스가 없어 조회하지 않는다", file=sys.stderr)
        return
    tag, version = found
    vulns = lookup(version)
    seen = alerted(i["body"] for i in json.loads(
        gh("issue", "list", "--label", LABEL, "--state", "all", "--limit", "1000", "--json", "body")))
    new = [v for v in unfixed(vulns) if v["id"] not in seen]
    fixes = sorted(fixes_of(vulns))
    print(f"{tag}, glibc {version}: 수정판 {fixes}, 새 미수정 {[v['id'] for v in new]}", file=sys.stderr)
    if new:
        create_issue(*unfixed_issue(tag, version, new), [v["id"] for v in new])
    # 모두 이미 실패를 알린 것이면 다시 시도하지 않는다
    if set(fixes) - seen:
        taken = {t["name"] for t in json.loads(gh("api", "--paginate", "repos/{owner}/{repo}/tags?per_page=100"))}
        print(f"tag={next_tag(tag, taken)}\nfixes={' '.join(fixes)}")


def check(version):
    fixes = sorted(fixes_of(lookup(version)))
    if fixes:
        sys.exit(f"glibc {version}에는 이미 수정판이 나온 취약점이 있다: {' '.join(fixes)}")
    print(f"glibc {version}: 적용하지 않은 수정판이 없다")


def failed(tag, names):
    url = f"https://github.com/{os.environ['GITHUB_REPOSITORY']}/actions/runs/{os.environ['GITHUB_RUN_ID']}"
    create_issue(*failed_issue(tag, names, url), names)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("scan")
    sub.add_parser("check").add_argument("--version", required=True)
    p = sub.add_parser("failed")
    for name in ("--tag", "--fixes"):
        p.add_argument(name, required=True)
    a = ap.parse_args()
    if a.cmd == "scan":
        scan()
    elif a.cmd == "check":
        check(a.version)
    else:
        failed(a.tag, a.fixes.split())


if __name__ == "__main__":
    main()
