# 피해 범위 실험용 앱 이미지. 마스터 1 + sync 워커 4.
# --timeout 600: 기본값(30초)이면 gunicorn 마스터가 오래 걸리는 /export 워커를 먼저 죽인다.
#                대용량 내보내기 엔드포인트에서 흔히 늘리는 설정을 따른다.
FROM python:3.12-slim
RUN pip install --no-cache-dir gunicorn==23.0.0
WORKDIR /app
COPY app.py /app/app.py
# 접근 로그는 끈다. 제한된 디스크 대역폭에 실험과 무관한 쓰기가 섞이지 않게 한다(워커 시작·종료 로그는 남는다).
CMD ["gunicorn", "--bind", "0.0.0.0:8000", "--workers", "4", "--timeout", "600", "app:app"]
