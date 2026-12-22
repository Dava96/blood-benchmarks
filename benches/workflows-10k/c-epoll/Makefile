CC = clang
CFLAGS ?= -std=c11 -O3 -march=x86-64-v3 -flto=thin -pthread -Wall -Wextra
LDFLAGS ?= -lsqlite3
OUT ?= c-wf

.PHONY: all clean

all: $(OUT)

$(OUT): main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(OUT)