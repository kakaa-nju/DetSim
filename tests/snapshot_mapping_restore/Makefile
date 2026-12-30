CC = gcc
CFLAGS = -O0 -g -gdwarf-4 -Wall -Wextra -fPIE
LDFLAGS = -pie

all: test

test: test.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f test
