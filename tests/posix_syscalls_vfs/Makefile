CFLAGS = -gdwarf-4 -g -O1 -Wall -Wextra

all: test

test: test.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f test
