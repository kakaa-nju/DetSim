CFLAGS = -gdwarf-4 -g -O1 -fno-omit-frame-pointer

.PHONY: all clean

all: test

test: test.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f test
