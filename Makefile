.PHONY: help build test zig-test demo demo-duplex check clean

ZIG ?= $(shell command -v zig || echo /opt/homebrew/bin/zig)

help: ## Show available targets
	@awk 'BEGIN {FS = ":.*##"} /^[a-zA-Z0-9_\/-]+:.*##/ {printf "  \033[36m%-12s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

build: ## Build pure-Zig BEL2 engine and bel2-run PTY proxy
	cd zig && $(ZIG) build

test: ## Run Python + C99 protocol conformance tests
	python3 -m unittest discover -s tests -v

zig-test: ## Run pure-Zig Layer 1/2/3 unit tests (incl. SHM & Opus roundtrip)
	cd zig && $(ZIG) build test

demo: build ## Run live playback + subtitle demo via bel2-run
	./zig/zig-out/bin/bel2-run python3 examples/bel2_demo.py

demo-duplex: build ## Run 2-way full-duplex Opus mic capture + VU meter demo
	./zig/zig-out/bin/bel2-run --allow-mic python3 examples/bel2_duplex_demo.py

check: test zig-test ## Run all pre-commit checks (Python + C99 + Zig)

clean: ## Remove temporary build artifacts
	rm -rf __pycache__ reference/__pycache__ tests/__pycache__ zig/.zig-cache zig/zig-out
