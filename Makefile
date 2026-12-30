CC ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra
CFLAGS += -pthread
UNAME := $(shell uname -s)
ifeq ($(UNAME),Darwin)
EXPORT := -Wl,-export_dynamic
PLUGIN_LD := -undefined dynamic_lookup
else
CFLAGS += -D_GNU_SOURCE
EXPORT := -rdynamic
PLUGIN_LD :=
endif
PLUGIN = $(CC) $(CFLAGS) -shared -fPIC -DJUST_BUILD_PLUGIN -Isrc $(PLUGIN_LD)

.PHONY: all core sqlite http http-plain test test-libs clean
all: core
core: just
just: src/just.c src/main.c src/just.h src/re.c
	$(CC) $(CFLAGS) src/just.c src/main.c -o $@ $(EXPORT) -lm -ldl
sqlite: just_sqlite.so
just_sqlite.so: libs/sqlite/just_sqlite.c src/just.h
	$(PLUGIN) -Ilibs/sqlite libs/sqlite/just_sqlite.c libs/sqlite/sqlite3.c -o $@
# needs the system mbedTLS 2.28 or 3.6 development package
http: src/just.h
	$(PLUGIN) libs/http/just_http.c -o just_http.so -lmbedtls -lmbedx509 -lmbedcrypto
http-plain: src/just.h
	$(PLUGIN) -DJUST_NO_TLS libs/http/just_http.c -o just_http.so
test: core
	./just tests/core.just
test-libs: core sqlite http-plain
	./just tests/sqlite.just
	./just tests/http.just
clean:
	rm -f just just_sqlite.so just_http.so
