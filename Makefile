# s1 — complexity-routing LLM proxy (C23, Linux only).
#
# The Makefile is the whole build (no CMake): plain gcc, one object tree per
# flavor, and the system's libcurl / libmicrohttpd / libcjson.
#   make            # → dist/s1            (release tree: build/)
#   make test       # unit + end-to-end tests (mock decider and upstreams)
#   make debug      # -g -O0 tree for gdb/lldb (build-debug/)
#   make run        # run the release proxy against CONFIG=s1.toml
#   make install    # copy dist/s1 to ~/.local/bin
#   make clean

BINARY      := s1
DIST        := dist
BUILD       := build
BUILD_DEBUG := build-debug
PREFIX      ?= $(HOME)/.local/bin
CONFIG      ?= s1.toml
URL         ?= http://192.168.1.190:1970

CC := gcc
# gcc 13 has no -std=c23; c2x is the same standard until it lands.
STD := $(shell $(CC) -std=c23 -E -x c /dev/null >/dev/null 2>&1 && echo -std=c23 || echo -std=c2x)
DEFS := -D_GNU_SOURCE
INC := -Isrc -Itests
PKG := $(shell pkg-config --cflags libcurl libmicrohttpd libcjson libcjson_utils)
WARN := -Wall -Wextra -Wpedantic -Werror
LIBS := $(shell pkg-config --libs libcurl libmicrohttpd libcjson libcjson_utils) -lpthread

SRCS := $(wildcard src/*.c) $(wildcard src/anthropic/*.c)
CORE := $(filter-out src/main.c,$(SRCS))
TEST_SRC := tests/test_util.c tests/mock.c
TESTS := s1_unit s1_e2e

.PHONY: help build debug run run-debug sample test vet fmt install clean

.DEFAULT_GOAL := build

# --- per-tree build (OBJDIR/CFLAGS arrive from the invoking target) ----------

OBJDIR ?= $(BUILD)
CFLAGS ?= -O2 -DNDEBUG

objs = $(patsubst %.c,$(OBJDIR)/%.o,$(1))
DEPS := $(shell find $(OBJDIR) -name '*.d' 2>/dev/null)

all: $(OBJDIR)/$(BINARY) $(addprefix $(OBJDIR)/,$(TESTS))

$(OBJDIR)/$(BINARY): $(call objs,src/main.c) $(call objs,$(CORE))
	$(CC) $(CFLAGS) $^ -o $@ $(LIBS)

# Both test binaries link the whole core plus the shared test harness.
$(OBJDIR)/s1_unit: $(OBJDIR)/tests/unit.o $(call objs,$(TEST_SRC)) $(call objs,$(CORE))
	$(CC) $(CFLAGS) $^ -o $@ $(LIBS)

$(OBJDIR)/s1_e2e: $(OBJDIR)/tests/e2e.o $(call objs,$(TEST_SRC)) $(call objs,$(CORE))
	$(CC) $(CFLAGS) $^ -o $@ $(LIBS)

$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(DEFS) $(INC) $(PKG) $(WARN) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS)

# Run every test binary under $(1); show output only for failures.
define RUN_TESTS
	fail=0; for t in $(TESTS); do \
	  out=$$($(1)/$$t 2>&1) && echo "PASS  $$t" \
	    || { echo "FAIL  $$t"; echo "$$out"; fail=1; }; \
	done; exit $$fail
endef

help: ## Show available targets
	@awk 'BEGIN {FS = ":.*?## "} /^[a-zA-Z_-]+:.*?## / {printf "  \033[36m%-10s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

build: ## Build release binary → dist/s1
	@$(MAKE) --no-print-directory all OBJDIR=$(BUILD) CFLAGS="-O2 -DNDEBUG"
	@mkdir -p $(DIST)
	cp -f $(BUILD)/$(BINARY) $(DIST)/$(BINARY)
	@echo "built $(DIST)/$(BINARY)"

debug: ## Build the debug tree (build-debug/, -g -O0) for gdb/lldb
	@$(MAKE) --no-print-directory all OBJDIR=$(BUILD_DEBUG) CFLAGS="-g -O0"
	@echo "built $(BUILD_DEBUG)/$(BINARY) (plus $(TESTS))"

run: build ## Run the release proxy (CONFIG=s1.toml)
	./$(DIST)/$(BINARY) --config $(CONFIG)

run-debug: debug ## Run the debug binary (build-debug/s1) with the same CONFIG
	./$(BUILD_DEBUG)/$(BINARY) --config $(CONFIG)

# jq filter for `make sample`: slurps the reply body and a trailer curl writes
# with the routing headers, then prints a summary and the answer.
define SAMPLE_JQ
.[-1] as $$meta
| (if length > 1 then .[0] else {} end) as $$body
| ($$body.choices[0].message.content // $$body.error.message
    // "(no answer; finish_reason=\($$body.choices[0].finish_reason // "none"))") as $$answer
| "────────────────────────────────────────────────────────────",
  "prompt    \($$prompt)",
  "tier      \($$meta.tier)",
  "decision  \($$meta.decision)",
  "model     \($$body.model // "-")",
  "http      \($$meta.http)",
  "tokens    \($$body.usage.prompt_tokens // "-") in / \($$body.usage.completion_tokens // "-") out",
  "",
  ($$answer | sub("^\\s+"; "")),
  ""
endef
export SAMPLE_JQ

SAMPLE = jq -n --arg prompt "$$PROMPT" \
		'{model: "s1-auto", max_tokens: 4096, messages: [{role: "user", content: $$prompt}]}' \
	| curl -sS $(URL)/v1/chat/completions -H 'Content-Type: application/json' -d @- \
		-w '\n{"tier":"%header{x-s1-tier}","decision":"%header{x-s1-decision}","http":"%{http_code}"}' \
	| jq -rs --arg prompt "$$PROMPT" "$$SAMPLE_JQ"

sample: ## Send one routine and one demanding coding request to a running proxy (needs curl + jq; URL=...)
	@PROMPT='Write a one-line Python function that returns the square of a number.'; $(SAMPLE)
	@PROMPT='Our Rust HTTP service intermittently deadlocks under load since we added a connection pool shared across tokio tasks. Explain how to find the root cause, the likely lock-ordering and async-mutex mistakes, and outline a refactor across the pool, handler and shutdown modules. Keep the answer under 200 words.'; $(SAMPLE)

test: ## Unit + end-to-end tests (mock decider and upstreams)
	@$(MAKE) --no-print-directory all OBJDIR=$(BUILD) CFLAGS="-O2 -DNDEBUG"
	@$(call RUN_TESTS,$(BUILD))

FMT_SOURCES := src/*.c src/*.h src/anthropic/*.c src/anthropic/*.h tests/*.c tests/*.h

vet: ## strict -Werror rebuild + tests + format check
	@$(MAKE) --no-print-directory clean
	@$(MAKE) --no-print-directory all OBJDIR=$(BUILD) CFLAGS="-O2 -DNDEBUG"
	@$(call RUN_TESTS,$(BUILD))
	@if command -v clang-format >/dev/null 2>&1; then \
		clang-format --dry-run -Werror $(FMT_SOURCES); \
	else \
		echo "clang-format not found; skipping format check"; \
	fi

fmt: ## Format the code
	clang-format -i $(FMT_SOURCES)

install: build ## Install to PREFIX (default ~/.local/bin)
	@mkdir -p $(PREFIX)
	install -m 0755 $(DIST)/$(BINARY) $(PREFIX)/$(BINARY)

clean: ## Remove build artifacts
	rm -rf $(BUILD) $(BUILD_DEBUG) $(DIST)
