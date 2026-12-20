CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11
ASAN_FLAGS := -fsanitize=address -g -O1 -fno-omit-frame-pointer
PYINC   := $(shell python3-config --includes)
PYLIB   := $(shell python3-config --ldflags --embed)

BUILD   := build
LIBSSH2 := $(BUILD)/libssh2
LIBRSYNC:= $(BUILD)/librsync
LIBSSH2_A := $(LIBSSH2)/src/libssh2.a
LIBRSYNC_A:= $(LIBRSYNC)/librsync.a
BIN     := $(BUILD)/lifesaver
BIN_ASAN:= $(BUILD)/lifesaver-asan
SRCS    := $(wildcard src/*.c)

all: $(BIN)

$(LIBSSH2_A):
	cmake -S vendor/libssh2 -B $(LIBSSH2) -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF \
		-DCRYPTO_BACKEND=OpenSSL -DENABLE_ZLIB_COMPRESSION=ON
	cmake --build $(LIBSSH2) --parallel

$(LIBRSYNC_A):
	cmake -S vendor/librsync -B $(LIBRSYNC) -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DBUILD_RDIFF=OFF
	cmake --build $(LIBRSYNC) --parallel

$(BIN): $(SRCS) $(wildcard src/*.h) $(LIBSSH2_A) $(LIBRSYNC_A)
	$(CC) $(CFLAGS) $(PYINC) -Ivendor/libssh2/include -Ivendor/librsync/src \
		-o $@ $(SRCS) \
		$(LIBSSH2_A) $(LIBRSYNC_A) \
		$(PYLIB) -lssl -lcrypto -lz

$(BIN_ASAN): $(SRCS) $(wildcard src/*.h) $(LIBSSH2_A) $(LIBRSYNC_A)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) $(PYINC) -Ivendor/libssh2/include -Ivendor/librsync/src \
		-o $@ $(SRCS) \
		$(LIBSSH2_A) $(LIBRSYNC_A) \
		$(PYLIB) -lssl -lcrypto -lz

test: $(BIN)
	@BIN="$(BIN)" sh tests/test.sh

leakcheck: $(BIN_ASAN)
	@ASAN_BIN="$(BIN_ASAN)" sh tests/leakcheck.sh

clean:
	rm -rf $(BUILD)

.PHONY: all clean test leakcheck
