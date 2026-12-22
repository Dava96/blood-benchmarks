ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS ?= -O3 -march=x86-64-v3 -flto=thin -pthread -Wall -Wextra -std=c11
LDFLAGS ?= -pthread -flto=thin
OUT ?= c-epoll

.PHONY: all clean

all: $(OUT)

$(OUT): main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(OUT)