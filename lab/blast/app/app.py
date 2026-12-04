"""cgroup 단위 종료의 피해 범위 실험용 웹 앱 (gunicorn sync 워커 여러 개로 실행).

경로
  /         일반 요청. 0.2초 대기(DB 대기 흉내) 후 처리한 워커의 식별자(PID@시작 시각 ms)를 돌려준다.
  /export   무거운 요청(대용량 내보내기 흉내). 이 요청을 맡은 워커의 메모리를 초당 rate_mib씩
            size_mib까지 늘리고 hold_sec 동안 쥐고 있다가 응답한다.
            쿼리: size_mib(기본 650), rate_mib(기본 4), hold_sec(기본 600)

메모리는 bytes 곱셈으로 만든다. 내용을 실제로 써 넣으므로 할당 즉시 물리 메모리를 차지한다.
"""
import os
import time
from urllib.parse import parse_qs

MIB = 1 << 20
NORMAL_DELAY_SEC = 0.2
TICK_SEC = 0.25

# 워커 식별자. 컨테이너 안 PID는 재시작해도 같은 번호(7, 8, …)가 다시 나오므로 시작 시각을 붙인다.
# --preload를 쓰지 않으므로 이 모듈은 워커마다 fork 뒤에 따로 불러와진다.
WORKER_TAG = f"{os.getpid()}@{time.time_ns() // 1_000_000}"


def _int_arg(qs, name, default):
    try:
        return int(qs.get(name, [default])[0])
    except ValueError:
        return default


def _export(qs):
    size = _int_arg(qs, "size_mib", 650)
    rate = _int_arg(qs, "rate_mib", 4)
    hold_sec = _int_arg(qs, "hold_sec", 600)
    # 한 틱에 늘릴 양. 초당 rate MiB를 4번에 나눠 쌓는다(정수 MiB 단위로 맞추려고 KiB로 계산).
    step = max(1, rate * 1024 // 4) * 1024
    hold = []
    total = 0
    while total < size * MIB:
        n = min(step, size * MIB - total)
        hold.append(b"x" * n)
        total += n
        time.sleep(TICK_SEC)
    time.sleep(hold_sec)
    return f"export done pid={os.getpid()} mib={total // MIB}\n"


def app(environ, start_response):
    path = environ.get("PATH_INFO", "/")
    qs = parse_qs(environ.get("QUERY_STRING", ""))
    if path == "/export":
        body = _export(qs)
    else:
        time.sleep(NORMAL_DELAY_SEC)
        body = f"{WORKER_TAG}\n"
    data = body.encode()
    start_response("200 OK", [("Content-Type", "text/plain"), ("Content-Length", str(len(data)))])
    return [data]
