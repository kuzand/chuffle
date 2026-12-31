CFLAGS ?= -O3 -std=c11 -Wall -Wextra -Wpedantic

.PHONY: all clean

all: chuffle

chuffle: chuffle.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

bench: chuffle bench.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ bench.c $(LDLIBS)

clean:
	rm -f chuffle bench
