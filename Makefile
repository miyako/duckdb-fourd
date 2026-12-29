PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=fourd
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# The unit tests, and the SQL tests against recorded conversations with 4D (test/run.py), run with "make test" too
EXT_FLAGS += -DFOURD_UNIT_TESTS=ON
PYTHON ?= python3

.PHONY: test_replay
test_release: test_replay
test_replay:
	@if [ "$(SKIP_TESTS)" = "1" ]; then \
		echo "Replay tests are skipped in this run..."; \
	else \
		set -e; \
		$(PYTHON) test/run.py; \
		$(PYTHON) test/connections.py; \
		if [ -x build/release/test/fourd_unit_tests ]; then build/release/test/fourd_unit_tests; fi; \
		if [ -x build/release/test/fourd_unit_tests.exe ]; then build/release/test/fourd_unit_tests.exe; fi; \
	fi
