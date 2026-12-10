CC ?= gcc
CFLAGS ?= -O2 -g -std=c17 -Wall -Wextra -Wpedantic
LDLIBS = -pthread -lm
.PHONY: all test clean sanitize
all: rate-limiter
rate-limiter: main.c
	$(CC) $(CFLAGS) -pthread $< -o $@ $(LDLIBS)
test: rate-limiter
	./rate-limiter --test
sanitize:
	$(CC) -std=c17 -g -O1 -Wall -Wextra -pthread -fsanitize=address,undefined main.c -o rate-limiter-sanitize $(LDLIBS)
	./rate-limiter-sanitize --test
clean:
	rm -f rate-limiter rate-limiter-sanitize
