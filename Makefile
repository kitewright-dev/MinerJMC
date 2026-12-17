CC       ?= gcc
CFLAGS   ?= -O3 -std=gnu11 -Wall -Wextra -pthread
SRC      := src/main.c src/sha256.c src/stratum.c src/json.c src/gpu_cl.c src/util.c
BIN      := minerjmc
LDLIBS   := -lpthread -ldl -lm

all: $(BIN)
$(BIN): $(SRC) $(wildcard src/*.h)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $(SRC) $(LDLIBS)

# Windows (cross-compile from Linux with mingw-w64, posix threads)
windows: $(SRC) $(wildcard src/*.h)
	x86_64-w64-mingw32-gcc-posix $(CFLAGS) -static -o $(BIN).exe $(SRC) -lws2_32 -lpthread

# Fast-cycling fee windows and a local fee pool, for tests only
test-bin: $(SRC) $(wildcard src/*.h)
	$(CC) $(CFLAGS) -DFEE_INTERVAL_S=12 -DFEE_DURATION_S=5 -DFEE_POOL_HOST='"127.0.0.1"' -DFEE_POOL_PORT='"13334"' -o $(BIN)-test $(SRC) $(LDLIBS)

test: $(BIN) test-bin
	./$(BIN) --selftest
	python3 tests/e2e.py

clean:
	rm -f $(BIN) $(BIN)-test $(BIN).exe
.PHONY: all windows test test-bin clean
