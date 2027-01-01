CC ?= gcc
CFLAGS ?= -Os -s -Wno-deprecated-declarations
LDLIBS ?= -lssl -lcrypto -lpthread

all: fakecloud

fakecloud: fakecloud.c embedded.h hash.h hash_consts.h index_html.h
	$(CC) $(CFLAGS) -o $@ fakecloud.c $(LDLIBS)

# 兼容: 仍可用同一源码编静态版（需要可用的静态 OpenSSL/glibc）
static: fakecloud.c embedded.h hash.h hash_consts.h index_html.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -static -o fakecloud-static fakecloud.c $(LDLIBS) -ldl

clean:
	rm -f fakecloud fakecloud-static
