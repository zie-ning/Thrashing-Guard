# Thrash Guard 빌드
#
#   make                 # glibc 정적 링크로 thrash-guard 빌드
#   make LIBC=musl       # musl 정적 링크 빌드 (musl-tools 필요)
#   make test            # 단위 테스트 (ASan/UBSan, 동적 링크). -j4를 주면 동시에 빌드하고 실행한다
#   make test-tsan       # 스레드 데이터 경쟁 검사 (ThreadSanitizer)
#   make lint            # cppcheck 정적 분석
#   make test-verify     # CI가 쓰는 스크립트 시험: VM 검사의 판정·보고, glibc 취약점 알림 (VM과 네트워크 없이 돈다)
#
# libc 선택: glibc·musl 두 빌드를 모두 지원하고, M3에서 실측해 기본값을 고른다.

LIBC ?= glibc
ifeq ($(LIBC),musl)
CC := musl-gcc
else ifneq ($(LIBC),glibc)
$(error LIBC는 glibc 또는 musl 이어야 한다: $(LIBC))
endif

CSTD   := -std=c11 -D_GNU_SOURCE -pthread
WARN   := -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes \
          -Wmissing-prototypes -Wcast-align -Wpointer-arith -Werror
CFLAGS ?= -O2 -g
INC    := -Isrc/common -Isrc/daemon

BUILD  := build/$(LIBC)
TBUILD := build/test

COMMON_SRC := src/common/procfs.c src/common/selfprot.c src/common/fmt.c src/common/cgscan.c
# 데몬 모듈. main.c를 뺀 나머지는 테스트에도 함께 링크한다.
DAEMON_LIB_SRC := src/daemon/config.c src/daemon/policy.c src/daemon/targets.c \
                  src/daemon/scanner.c src/daemon/judge.c src/daemon/killer.c src/daemon/log.c \
                  src/daemon/sample.c src/daemon/engine.c src/daemon/loop.c src/daemon/protect.c src/daemon/match.c src/daemon/envcheck.c \
                  src/daemon/procinfo.c
DAEMON_SRC := src/daemon/main.c

DAEMON  := $(BUILD)/thrash-guard

.PHONY: all test test-tsan run-daemon run-tsan-daemon test-verify lint clean FORCE

all: $(DAEMON)

$(DAEMON): $(COMMON_SRC) $(DAEMON_LIB_SRC) $(DAEMON_SRC) $(wildcard src/common/*.h src/daemon/*.h)
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) $(CFLAGS) $(INC) -static -o $@ $(COMMON_SRC) $(DAEMON_LIB_SRC) $(DAEMON_SRC)

# 테스트는 sanitizer를 쓰기 위해 동적 링크로 빌드한다. musl-gcc는 sanitizer를
# 지원하지 않으므로 LIBC와 무관하게 시스템 컴파일러를 쓴다.
TEST_CC ?= cc
TEST_CFLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
               -fno-sanitize-recover=all -DTG_FIXTURE_DIR='"tests/fixtures"'
TESTS := $(TBUILD)/test_procfs $(TBUILD)/test_fmt $(TBUILD)/test_cgscan \
         $(TBUILD)/test_config $(TBUILD)/test_policy $(TBUILD)/test_targets \
         $(TBUILD)/test_judge $(TBUILD)/test_killer $(TBUILD)/test_engine $(TBUILD)/test_protect $(TBUILD)/test_match $(TBUILD)/test_envcheck $(TBUILD)/test_noalloc $(TBUILD)/test_log $(TBUILD)/test_procinfo

HDRS := $(wildcard src/common/*.h src/daemon/*.h)

# 시스템 호출 실패를 넣는 테스트(tests/fault.h)는 링커가 호출을 가로채게 한다. 데몬 빌드에는 영향이 없다.
%/test_engine %/test_targets %/test_protect: TEST_LDFLAGS := -Wl,--wrap=pread,--wrap=openat,--wrap=fstatat,--wrap=tg_pidfd_signal

# 데몬 소스는 새니타이저마다 한 번만 컴파일해 모든 테스트가 함께 링크한다.
TEST_OBJ := $(patsubst %.c,$(TBUILD)/obj/%.o,$(COMMON_SRC) $(DAEMON_LIB_SRC))

$(TBUILD)/obj/%.o: %.c $(HDRS)
	@mkdir -p $(@D)
	$(TEST_CC) $(CSTD) $(WARN) $(TEST_CFLAGS) $(INC) -c -o $@ $<

$(TBUILD)/test_%: tests/test_%.c $(TEST_OBJ) $(HDRS) $(wildcard tests/*.h)
	@mkdir -p $(@D)
	$(TEST_CC) $(CSTD) $(WARN) $(TEST_CFLAGS) $(INC) -Itests $(TEST_LDFLAGS) -o $@ $< $(TEST_OBJ)

# 무할당 시험은 malloc을 직접 가로채므로 sanitizer 없이 따로 빌드한다.
$(TBUILD)/test_noalloc: tests/test_noalloc.c $(COMMON_SRC) $(DAEMON_LIB_SRC) $(wildcard tests/*.h)                         $(wildcard src/common/*.h src/daemon/*.h)
	@mkdir -p $(@D)
	$(TEST_CC) $(CSTD) $(WARN) -O1 -g $(INC) -Itests -o $@ $< $(COMMON_SRC) $(DAEMON_LIB_SRC)

# 테스트마다 타깃을 하나씩 두어 make -j로 동시에 실행한다. 출력은 프로그램이 끝난 뒤 한꺼번에 내보내
# 섞이지 않게 한다.
test: $(TESTS:%=run/%) run-daemon

run/%: % FORCE
	@out=$$(./$< 2>&1); rc=$$?; printf '== %s\n%s\n' "$<" "$$out"; exit $$rc

# 데몬 자체도 새니타이저로 빌드해 켜고 끈다. 테스트에 링크하지 않는 main.c와 시작·종료 순서를 검사한다.
$(TBUILD)/thrash-guard: $(DAEMON_SRC) $(TEST_OBJ) $(HDRS)
	$(TEST_CC) $(CSTD) $(WARN) $(TEST_CFLAGS) $(INC) -o $@ $(DAEMON_SRC) $(TEST_OBJ)

run-daemon: $(TBUILD)/thrash-guard tests/daemon_run.sh FORCE
	@out=$$(bash tests/daemon_run.sh ./$< 2>&1); rc=$$?; printf '== %s\n%s\n' "$<" "$$out"; exit $$rc

FORCE:

# 스레드를 쓰는 모듈(로그 링버퍼, 스캔 스레드)의 데이터 경쟁 검사. ThreadSanitizer는
# AddressSanitizer와 함께 쓸 수 없어 별도 빌드로 돌린다.
TSBUILD := build/tsan
TSAN_TESTS := $(TSBUILD)/test_log $(TSBUILD)/test_targets $(TSBUILD)/test_engine

TSAN_CFLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=thread \
               -fno-sanitize-recover=all -DTG_FIXTURE_DIR='"tests/fixtures"'
TSAN_OBJ := $(patsubst %.c,$(TSBUILD)/obj/%.o,$(COMMON_SRC) $(DAEMON_LIB_SRC))

$(TSBUILD)/obj/%.o: %.c $(HDRS)
	@mkdir -p $(@D)
	$(TEST_CC) $(CSTD) $(WARN) $(TSAN_CFLAGS) $(INC) -c -o $@ $<

$(TSBUILD)/test_%: tests/test_%.c $(TSAN_OBJ) $(HDRS) $(wildcard tests/*.h)
	@mkdir -p $(@D)
	$(TEST_CC) $(CSTD) $(WARN) $(TSAN_CFLAGS) $(INC) -Itests $(TEST_LDFLAGS) -o $@ $< $(TSAN_OBJ)

# 최신 커널의 주소 무작위화(vm.mmap_rnd_bits)가 ThreadSanitizer와 충돌하는 환경이 있어,
# 시스템 설정은 건드리지 않고 프로세스 단위로 무작위화를 끄고(setarch -R) 실행한다.
test-tsan: $(TSAN_TESTS:%=run-tsan/%) run-tsan-daemon

run-tsan/%: % FORCE
	@out=$$(setarch $$(uname -m) -R ./$< 2>&1); rc=$$?; printf '== %s\n%s\n' "$<" "$$out"; exit $$rc

$(TSBUILD)/thrash-guard: $(DAEMON_SRC) $(TSAN_OBJ) $(HDRS)
	$(TEST_CC) $(CSTD) $(WARN) $(TSAN_CFLAGS) $(INC) -o $@ $(DAEMON_SRC) $(TSAN_OBJ)

run-tsan-daemon: $(TSBUILD)/thrash-guard tests/daemon_run.sh FORCE
	@out=$$(bash tests/daemon_run.sh setarch $$(uname -m) -R ./$< 2>&1); rc=$$?; printf '== %s\n%s\n' "$<" "$$out"; exit $$rc

test-verify:
	python3 verify/test_judge.py
	python3 verify/test_report.py
	python3 security/test_glibc_alert.py

lint:
	cppcheck --enable=warning,performance,portability --std=c11 --error-exitcode=1 \
	    --inline-suppr --quiet -Isrc/common src tests

clean:
	rm -rf build
