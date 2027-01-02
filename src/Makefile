CC ?= gcc
CFLAGS ?= -Os -s -Wno-deprecated-declarations
LDLIBS ?= -lssl -lcrypto -lpthread
GO ?= go

all: fakecloud_ui go_srv_src/fakecloud

fakecloud_ui: fakecloud.c embedded.h hash.h hash_consts.h index_html.h
	$(CC) $(CFLAGS) -o $@ fakecloud.c $(LDLIBS)

go_srv_src/fakecloud: go_srv_src/main.go go_srv_src/payload.json go_srv_src/fullchain.pem go_srv_src/leaf.key
	cd go_srv_src && CGO_ENABLED=0 $(GO) build -trimpath -ldflags='-s -w' -o fakecloud .

static: fakecloud.c embedded.h hash.h hash_consts.h index_html.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -static -o fakecloud_ui-static fakecloud.c $(LDLIBS) -ldl

clean:
	rm -f fakecloud_ui fakecloud_ui-static go_srv_src/fakecloud
