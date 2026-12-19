CC ?= cc
AR ?= ar
CFLAGS ?= -O2 -g -Wall -Wextra -Wpedantic
BUILD ?= build
BIN ?= rate-limiter
LIB ?= libratelimiter.a
COMPILE = $(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc $(CFLAGS) -std=c17 -pthread
LINK = $(CC) $(CFLAGS) $(LDFLAGS) -pthread
CORE = $(BUILD)/src/budget.o $(BUILD)/src/limiter.o
APP = $(BUILD)/src/main.o $(BUILD)/src/report.o $(BUILD)/tests/self_test.o

.PHONY: all test stress sanitize tsan example clean
all: $(BIN) $(LIB)

$(BUILD)/%.o: %.c
	@mkdir -p $(@D)
	$(COMPILE) -MMD -MP -c $< -o $@

$(LIB): $(CORE)
	$(AR) rcs $@ $^

$(BIN): $(APP) $(LIB)
	$(LINK) $^ $(LDLIBS) -lm -o $@

example: $(LIB)
	$(COMPILE) examples/basic.c $(LIB) $(LDFLAGS) $(LDLIBS) -lm -o $(BUILD)/basic
	./$(BUILD)/basic

test: $(BIN) example
	./$(BIN) --test
	sh tests/cli.sh ./$(BIN)

stress: $(BIN)
	sh tests/stress.sh ./$(BIN)

sanitize:
	$(MAKE) BUILD=build/asan BIN=build/asan/runner LIB=build/asan/lib.a \
	    CFLAGS="-O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie" \
	    LDFLAGS="-no-pie" test

tsan:
	$(MAKE) BUILD=build/tsan BIN=build/tsan/runner LIB=build/tsan/lib.a \
	    CFLAGS="-O1 -g -Wall -Wextra -fsanitize=thread" test stress

clean:
	rm -rf build
	rm -f rate-limiter libratelimiter.a

-include $(CORE:.o=.d) $(APP:.o=.d)
