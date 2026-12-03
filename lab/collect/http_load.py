#!/usr/bin/env python3
"""VM 밖에서 웹 앱에 일정한 속도로 요청을 보내고 요청마다 결과를 기록한다 (피해 범위 실험).

요청은 예정 시각에 각자 새 스레드로 보낸다. 앞 요청이 오래 걸려도 다음 요청은 제때 나가므로
응답 불능 구간에도 기록이 촘촘히 남는다. 연결은 요청마다 새로 맺는다.

출력 형식(탭 구분, 헤더 포함):
  seq  start_unix_ns  end_unix_ns  outcome  detail

  outcome : ok | timeout | conn_error | http_error
  detail  : ok면 응답한 워커의 식별자(앱이 돌려준 값), 그 밖에는 오류 요약

QEMU 사용자 네트워크의 포트 포워딩은 VM 안 포트가 닫혀 있어도 연결을 일단 받은 뒤 끊는다.
그래서 "연결 거부"와 "연결 끊김"을 구분하지 않고 conn_error 하나로 센다.
"""

import argparse
import http.client
import signal
import sys
import threading
import time


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", required=True)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=9100)
    ap.add_argument("--path", default="/")
    ap.add_argument("--rate", type=float, default=10.0, help="초당 요청 수")
    ap.add_argument("--timeout", type=float, default=10.0, help="요청 제한 시간(초)")
    args = ap.parse_args()

    lock = threading.Lock()
    out = open(args.out, "a", buffering=1, encoding="utf-8")
    if out.tell() == 0:
        out.write("seq\tstart_unix_ns\tend_unix_ns\toutcome\tdetail\n")

    # 시각은 시작할 때 벽시계 한 번에 단조 시계의 경과를 더해 만든다. WSL 벽시계는 실행 중 약 2초씩
    # 뒤로 보정되는 일이 있어(예비·본 실행에서 끝이 시작보다 앞선 기록이 나왔다) 그대로 쓰면 지연과 순서가 틀어진다.
    wall0 = time.time_ns()
    mono0 = time.monotonic_ns()

    def now_ns() -> int:
        return wall0 + (time.monotonic_ns() - mono0)

    def one(seq: int) -> None:
        start = now_ns()
        outcome, detail = "ok", ""
        try:
            conn = http.client.HTTPConnection(args.host, args.port, timeout=args.timeout)
            try:
                conn.request("GET", args.path)
                resp = conn.getresponse()
                body = resp.read().decode(errors="replace").strip()
                if resp.status == 200:
                    detail = body
                else:
                    outcome, detail = "http_error", str(resp.status)
            finally:
                conn.close()
        except TimeoutError:
            outcome, detail = "timeout", ""
        except OSError as e:
            # 소켓 시간 초과는 TimeoutError(OSError의 하위)라 위에서 먼저 잡힌다.
            outcome, detail = "conn_error", type(e).__name__
        except http.client.HTTPException as e:
            outcome, detail = "conn_error", type(e).__name__
        end = now_ns()
        with lock:
            out.write(f"{seq}\t{start}\t{end}\t{outcome}\t{detail}\n")

    stop = threading.Event()
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGTERM, lambda *_: stop.set())

    interval = 1.0 / args.rate
    t0 = time.monotonic()
    seq = 0
    while not stop.is_set():
        threading.Thread(target=one, args=(seq,), daemon=True).start()
        seq += 1
        delay = t0 + seq * interval - time.monotonic()
        if delay > 0:
            stop.wait(delay)
    # 진행 중인 요청이 끝나도록 제한 시간만큼 기다린 뒤 닫는다.
    time.sleep(args.timeout + 1)
    with lock:
        out.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
