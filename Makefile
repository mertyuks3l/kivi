# kivi - a Redis-compatible key-value server
#
#   make                 build ./build/kivi
#   make test            unit + integration tests
#   make SANITIZE=1 test build and test with AddressSanitizer + UBSan
#   make bench           compare against redis-server with redis-benchmark
#   make web             build the browser demo into web/dist (needs Zig)

CC      ?= cc
CFLAGS  ?= -O2 -g
STD      = -std=c11 -D_GNU_SOURCE
WARN     = -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
           -Wpointer-arith -Wformat=2 -Wno-format-nonliteral
LDLIBS  ?=

ifeq ($(SANITIZE),1)
  CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
  LDFLAGS += -fsanitize=address,undefined
  BUILD   ?= build-san
endif
ifeq ($(WERROR),1)
  WARN += -Werror
endif

BUILD   ?= build
SRC      = $(wildcard src/*.c)
LIB_SRC  = $(filter-out src/main.c,$(SRC))
LIB_OBJ  = $(LIB_SRC:src/%.c=$(BUILD)/obj/%.o)
MAIN_OBJ = $(BUILD)/obj/main.o
TEST_SRC = $(wildcard tests/unit/*.c)
TEST_OBJ = $(TEST_SRC:tests/unit/%.c=$(BUILD)/obj/test/%.o)

BIN      = $(BUILD)/kivi
TEST_BIN = $(BUILD)/unit-tests

.PHONY: all test unit integration bench web format format-check clean

all: $(BIN)

$(BIN): $(LIB_OBJ) $(MAIN_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TEST_BIN): $(LIB_OBJ) $(TEST_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/obj/test/%.o: tests/unit/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(CFLAGS) -Isrc -MMD -MP -c -o $@ $<

unit: $(TEST_BIN)
	./$(TEST_BIN)

integration: $(BIN)
	KIVI_BIN=./$(BIN) python3 -m unittest discover -s tests/integration -v

test: unit integration

bench: $(BIN)
	./bench/run.sh ./$(BIN)

web:
	./web/build.sh
	node web/test.js

format:
	clang-format -i src/*.c src/*.h tests/unit/*.c tests/unit/*.h

format-check:
	clang-format --dry-run -Werror src/*.c src/*.h tests/unit/*.c tests/unit/*.h

clean:
	rm -rf build build-san

-include $(LIB_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_OBJ:.o=.d)
