# Local verification. Same harness and same gate as CI, so a green run here
# means the same thing a green run there does.
#
#   make -C verify fast      seconds  — language corpus, P0 gate
#   make -C verify verify    minutes  — full rescued corpus + monotonicity gate
#   make -C verify metric    long     — CPython Lib/test (the I6 number)
#   make -C verify perf      minutes  — real-world perf smoke set + artifacts
#   make -C verify hook      install a pre-push gate
#   make -C verify accept    adopt the current run as the new baseline

REPO    := $(abspath $(CURDIR)/..)
RUN     := $(CURDIR)/measure_run.py
CHECK   := $(CURDIR)/measure_compare.py
JOBS    ?= $(shell nproc 2>/dev/null || echo 4)
# Match the PR gate. See .github/workflows/verify.yml.
PYCFLAGS ?= --pyc-flag=-O0
# The oracle MUST be the runtime the subject actually embeds. pyc links a
# specific sysroot's libpython, so an oracle from anywhere else is measuring
# two different installations against each other -- which is what
# VERSION_TARGETING.md means by making the parse oracle and the differential
# oracle the same binary, and what verify/README.md means by "prefer
# --sysroot".
#
# This defaulted to empty, which silently used whatever `python3` was on PATH.
# It produced a REGRESSION report: /home/joe/local/bin/python3 and the sysroot
# are both 3.14.7 with an identical banner, so the comparator -- which keys on
# version, deliberately, so CI and local sysroots stay comparable -- accepted
# the pairing. test_build_details.py then "regressed", being precisely a test
# of installation-specific build metadata: exit 0 under one install, exit 1
# under the other, while the compiled binary followed the sysroot it embeds.
#
# Default it to the same sysroot pyc links, so the two cannot drift apart
# without someone saying so explicitly.
SYSROOT ?= $(PYC_SYSROOT)
ifeq ($(strip $(SYSROOT)),)
SYSROOT := $(HOME)/opt/py-sysroots/cp314-3.14.7-tier1
endif
UNUSED_SYSROOT ?=
OUT     ?= $(CURDIR)/current.json

ifeq ($(strip $(SYSROOT)),)
ORACLE_ARGS :=
else
ORACLE_ARGS := --sysroot $(SYSROOT)
endif

.PHONY: fast verify metric accept hook clean perf perf-full perf-table

## Seconds. The developer inner loop: language corpus, fail only on a silent
## wrong answer. That check needs no baseline -- exit 0 with the wrong stdout
## is a property of this run alone (CHARTER I1).
fast:
	@$(RUN) --corpus $(CURDIR)/corpus/language $(PYCFLAGS) \
	  --jobs $(JOBS) --run-timeout 10 --compile-timeout 60 \
	  --show 6 --fail-on-silent-wrong $(ORACLE_ARGS)

## The pre-push / PR-equivalent gate.
verify:
	@$(RUN) --corpus $(CURDIR)/corpus/language --corpus $(CURDIR)/corpus/known-gaps \
	  --corpus $(CURDIR)/corpus/concurrency \
	  $(PYCFLAGS) --jobs $(JOBS) --run-timeout 15 --compile-timeout 90 \
	  --show 12 --json $(OUT) $(ORACLE_ARGS)
	@$(CHECK) --baseline $(REPO)/compiler/baseline-language.json \
	          --require-baseline --current $(OUT)

## The north-star number (CHARTER I6). Slow; normally left to scheduled CI.
# $(PYCFLAGS) is not optional here. Baselines are keyed to the compiler flags
# they were recorded under (732970e), and this target was the one that did not
# pass them -- so every local `make metric` compiled at a different optimisation
# level than compiler/baseline-libtest.json and the comparator refused the
# comparison outright. It refuses loudly, which is the only reason this was
# visible at all. CI passes --pyc-flag=-O0 by hand (metric.yml), so the
# baseline itself and the nightly number were never affected.
metric:
	@$(RUN) --libtest $(PYCFLAGS) --jobs $(JOBS) \
	  --pyc $(REPO)/compiler/tools/pyc \
	  --stdlib $(SYSROOT)/lib/python3.14 \
	  --run-timeout 30 --compile-timeout 120 \
	  --show 20 --json $(CURDIR)/libtest.json $(ORACLE_ARGS)
	@$(CHECK) --baseline $(REPO)/compiler/baseline-libtest.json \
	          --current $(CURDIR)/libtest.json || true

## Adopt the last run as the baseline. Requires a reason in the commit message.
accept:
	@test -f $(OUT) || { echo "no $(OUT) — run 'make verify' first"; exit 1; }
	@$(CHECK) --update --baseline $(REPO)/compiler/baseline-language.json \
	          --current $(OUT)

PERF_FLAGS ?= --pyc-flag=-O2
## Real-world performance (STATUS.md 'Real-world performance'). The smoke set:
## 1 warmup + 7 timed runs per side, median, plus one --trace and one
## --flamegraph artifact per workload. Wall clock around the whole process,
## both sides under the pinned child_env (I5).
##
## PERF_FLAGS defaults to -O2 and deliberately does NOT inherit PYCFLAGS: the
## comparability key includes the compile flags, and mixing -O0 gate builds
## into a -O2 baseline is a different measurement, not a drift.
##
## perf_compare reports drift against verify/perf/baseline.json but is
## report-only here (like metric): alerts are warnings until run-to-run
## variance is characterised. CI runs the same comparison as a non-blocking
## PR smoke with the same semantics.
perf:
	@$(CURDIR)/perf_run.py --set smoke $(PERF_FLAGS) \
	  --json $(CURDIR)/perf.json --artifacts-dir $(CURDIR)/perf-artifacts \
	  $(ORACLE_ARGS)
	@$(CURDIR)/perf_compare.py --current $(CURDIR)/perf.json \
	  --baseline $(CURDIR)/perf/baseline.json || true

perf-full:
	@$(CURDIR)/perf_run.py --set full $(PERF_FLAGS) \
	  --json $(CURDIR)/perf-full.json --artifacts-dir $(CURDIR)/perf-full-artifacts \
	  $(ORACLE_ARGS)
	@$(CURDIR)/perf_compare.py --current $(CURDIR)/perf-full.json \
	  --baseline $(CURDIR)/perf/baseline.json || true

PERF_TABLE_FLAGS ?= --levels "-O0 -O1 -O2 -O3" --runs 7
## The optimize-sweep (performance-table) set. Heavy, deterministic programs --
## one per class the table reports -- each sized so a single CPython run lands
## in the ~60-180 s band. Unlike `perf`, this sweeps pyc across every
## optimization level (-O0 .. -O3): one compile and --runs timed runs per side,
## PER LEVEL, so it is the slow target. Like `metric`, it is report-only
## (perf_compare is report-only here; alerts are warnings until run-to-run
## variance is characterised), so the gate stays closed.
##
## It takes its own --levels (not PYCFLAGS / PERF_FLAGS): the sweep is the
## point -- one column per level -- and the comparability key keys on the per
## level compile flags. --json writes the record; --emit-table writes the
## workloads x levels Markdown table (verify/perf-table.md) that this section of
## the site embeds. --no-artifacts keeps it to the timing the table publishes.
perf-table:
	@$(CURDIR)/perf_run.py --set perf_table $(PERF_TABLE_FLAGS) \
	  --json $(CURDIR)/perf-table.json --emit-table $(CURDIR)/perf-table.md \
	  --no-artifacts $(ORACLE_ARGS)
	@echo "  report-only (like metric): $(CURDIR)/perf-table.json"
	@echo "  and $(CURDIR)/perf-table.md. Splice perf-table.md into"
	@echo "  docs/performance.md between the PERF_TABLE markers to publish it."

## Pre-push hook: runs the fast gate, refuses a push that introduces a P0.
hook:
	@printf '%s\n' \
	  '#!/bin/sh' \
	  '# installed by: make -C verify hook' \
	  'exec make -C "$$(git rev-parse --show-toplevel)/verify" fast' \
	  > $(REPO)/.git/hooks/pre-push
	@chmod +x $(REPO)/.git/hooks/pre-push
	@echo "installed $(REPO)/.git/hooks/pre-push (bypass with git push --no-verify)"

clean:
	@rm -f $(CURDIR)/current.json $(CURDIR)/libtest.json
