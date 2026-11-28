# Compiler and flags
CC = gcc
WARNINGS = -Wall -Wextra -Wformat=2 -Wshadow
CFLAGS = -std=gnu11 -O2 -g $(WARNINGS) -Iinclude -pthread -MMD -MP $(SQLITE_CFLAGS) $(EXTRA_CFLAGS)
LDFLAGS = -pthread $(EXTRA_LDFLAGS)
LDLIBS = $(SQLITE_LIBS)

# SQLite: pkg-config if it knows the library, else the usual -lsqlite3 (both overridable)
SQLITE_CFLAGS ?= $(shell pkg-config --cflags sqlite3 2>/dev/null)
SQLITE_LIBS ?= $(shell pkg-config --libs sqlite3 2>/dev/null || echo -lsqlite3)

# Directories
SRC_DIR = src
OBJ_DIR = obj
BIN_DIR = bin

# Target executable
TARGET = $(BIN_DIR)/server

# Source and object files
SRCS = $(wildcard $(SRC_DIR)/*.c)
OBJS = $(SRCS:$(SRC_DIR)/%.c=$(OBJ_DIR)/%.o)

# Default target
all: $(TARGET)

# Build the target executable
$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
	@echo "Build complete: $@"

# Compile source files to object files; -MMD -MP also writes .d files so that editing a header
# rebuilds every object that includes it
$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

-include $(OBJS:.o=.d)

# Same build with AddressSanitizer + UndefinedBehaviorSanitizer, in its own directories
SANITIZE = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
asan:
	$(MAKE) TARGET=$(BIN_DIR)/server-asan OBJ_DIR=$(OBJ_DIR)/asan \
		EXTRA_CFLAGS="$(SANITIZE) -O1" EXTRA_LDFLAGS="$(SANITIZE)"

# ThreadSanitizer build (data races)
tsan:
	$(MAKE) TARGET=$(BIN_DIR)/server-tsan OBJ_DIR=$(OBJ_DIR)/tsan \
		EXTRA_CFLAGS="-fsanitize=thread -O1" EXTRA_LDFLAGS="-fsanitize=thread"

# Integration tests: start real nodes on localhost and talk to them over TCP
test: all
	python3 tests/test_server.py

test-asan: asan
	KIVI_SERVER=$(BIN_DIR)/server-asan python3 tests/test_server.py

test-tsan: tsan
	KIVI_SERVER=$(BIN_DIR)/server-tsan python3 tests/test_server.py

# Clean up build artifacts
clean:
	rm -rf $(BIN_DIR) $(OBJ_DIR)
	@echo "Cleaned up build artifacts."

# Help target to display usage
help:
	@echo "Usage:"
	@echo "  make            - Build the server executable (bin/server)"
	@echo "  make test       - Build and run the integration tests"
	@echo "  make test-asan  - Run the tests against an AddressSanitizer/UBSan build"
	@echo "  make test-tsan  - Run the tests against a ThreadSanitizer build"
	@echo "  make clean      - Clean up build artifacts"
	@echo "  make help       - Display this help message"

# Phony targets
.PHONY: all asan tsan test test-asan test-tsan clean help
