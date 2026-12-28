CFLAGS = -gdwarf-4 -g -O1 -fno-omit-frame-pointer -pthread

.PHONY: all clean

all: test stack_check

test: test.c
	$(CC) $(CFLAGS) $< -o $@

stack_check: stack_check.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f test stack_check
