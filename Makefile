CC?= cc
CFLAGS+= -Wall -Wextra -O2 -pthread
PREFIX?= /usr/local
BINDIR= ${PREFIX}/bin
MANDIR= ${PREFIX}/man/man8
LIBEXECDIR= ${PREFIX}/libexec
CTL_GROUP?= wheel

TARGET= monbsd
SRC= src/monbsd.c
CTL= monbsd-ctl
CTL_SRC= src/monbsd-ctl.c

TEST_SRCS= tests/test_aperf.c tests/test_compile.c tests/test_cpuctl.c tests/test_cpuid.c tests/test_pci.c tests/test_statfs.c tests/test_uptime.c \
	tests/test_pcie_logic.c tests/test_telemetry_logic.c tests/test_ctl_logic.c tests/test_ctl_client.c tests/test_ctl_powerd.c tests/test_ui_logic.c tests/test_battery_logic.c
TESTS= $(TEST_SRCS:.c=)

BENCH_SRCS= benchmarks/bench.c benchmarks/bench_getifaddrs.c benchmarks/bench_opt.c
BENCH= $(BENCH_SRCS:.c=)

all: ${TARGET} ${CTL}

${TARGET}: ${SRC}
	${CC} ${CFLAGS} -DMONBSD_CTL_PATH=\"${LIBEXECDIR}/${CTL}\" ${SRC} -o ${TARGET} -pthread

${CTL}: ${CTL_SRC}
	${CC} ${CFLAGS} -DMONBSD_CTL_GROUP=\"${CTL_GROUP}\" ${CTL_SRC} -o ${CTL}

tests: ${TESTS}

bench: ${BENCH}

.SUFFIXES: .c
.c:
	${CC} ${CFLAGS} $< -o $@

# Most tests #include a whole source file, so they must rebuild when it
# changes or 'make check' runs a stale binary. Prerequisites only: the
# suffix rule above still supplies the recipe (and stays the one used).
tests/test_battery_logic tests/test_ctl_client tests/test_pci tests/test_pcie_logic \
tests/test_telemetry_logic tests/test_ui_logic: ${SRC}
tests/test_ctl_logic tests/test_ctl_powerd: ${CTL_SRC}

check: tests
	@pass=0; skip=0; fail=0; \
	for t in ${TESTS}; do \
		printf '== %s: ' "$$t"; \
		./$$t && rc=0 || rc=$$?; \
		if [ $$rc -eq 0 ]; then pass=$$((pass+1)); echo ok; \
		elif [ $$rc -eq 77 ]; then skip=$$((skip+1)); echo SKIP; \
		else fail=$$((fail+1)); echo FAIL; fi; \
	done; \
	echo "pass=$$pass skip=$$skip fail=$$fail"; \
	[ $$fail -eq 0 ]

clean:
	rm -f ${TARGET} ${CTL} ${TESTS} ${BENCH}

purge: uninstall clean
	@echo "All monbsd binaries and man pages purged from system paths."

install-user: ${TARGET}
	@if [ -n "$$HOME" ]; then \
		mkdir -p "$$HOME/.local/bin" && \
		install -m 755 ${TARGET} "$$HOME/.local/bin/${TARGET}" && \
		echo "installed (no setuid: MSR live-frequency path unavailable)"; \
	else \
		echo "\$$HOME is not set or empty; skipping user install."; \
	fi

uninstall-user:
	@if [ -n "$$HOME" ]; then \
		rm -f "$$HOME/.local/bin/${TARGET}"; \
		echo "monbsd removed from $$HOME/.local/bin/."; \
	else \
		echo "\$$HOME is not set or empty; skipping user uninstall."; \
	fi

.PHONY: all clean install uninstall install-user uninstall-user tests bench check purge rebuild

# CTL_GROUP and PREFIX are compiled into the binaries (the helper's group
# check, monbsd's helper path), and make cannot see that a variable changed,
# so install always rebuilds with the values it was given.
rebuild:
	rm -f ${TARGET} ${CTL}
	${MAKE} ${TARGET} ${CTL}

install: rebuild
	mkdir -p ${BINDIR}
	mkdir -p ${MANDIR}
	mkdir -p ${LIBEXECDIR}
	install -m 4755 -o root -g wheel ${TARGET} ${BINDIR}/${TARGET}
	install -m 4750 -o root -g ${CTL_GROUP} ${CTL} ${LIBEXECDIR}/${CTL}
	install -m 444 monbsd.8 ${MANDIR}/monbsd.8
	@echo "monbsd installed to ${BINDIR}/${TARGET} with setuid root."
	@echo "${CTL} installed to ${LIBEXECDIR}/${CTL} (setuid root, group ${CTL_GROUP})."
	@echo "Man page installed to ${MANDIR}/monbsd.8."

uninstall:
	rm -f ${BINDIR}/${TARGET}
	rm -f ${LIBEXECDIR}/${CTL}
	rm -f ${MANDIR}/monbsd.8
