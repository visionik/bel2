.PHONY: help test check clean

help: ## Show available targets
	@awk 'BEGIN {FS = ":.*##"} /^[a-zA-Z0-9_\/-]+:.*##/ {printf "  \033[36m%-12s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

test: ## Run Python + C99 protocol conformance tests
	python3 -m unittest discover -s tests -v

check: test ## Run all pre-commit checks

clean: ## Remove temporary build artifacts
	rm -rf __pycache__ reference/__pycache__ tests/__pycache__
