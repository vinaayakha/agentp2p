# make            build ./agentswarm with clang
# make universal  build ./agentswarm.com: one file for Linux, macOS, Windows and BSD (needs COSMOCC)
# make test       unit tests and network tests, with AddressSanitizer
# make fuzz       fuzz the parsers for 20 seconds
CC      = clang
CFLAGS  = -O2 -g
WARN    = -std=c17 -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion
DEFS    = -D_GNU_SOURCE -D_DARWIN_C_SOURCE -Ivendor
SAN     = -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
COSMOCC = cosmocc
VENDOR  = vendor/monocypher.c vendor/monocypher-ed25519.c
CORE    = src/util.c src/swarm.c
SRC     = $(CORE) src/dht.c src/team.c src/keys.c src/conn.c src/proc.c src/inbox.c src/session.c src/node.c src/main.c
HDR     = $(wildcard src/*.h) Makefile

agentswarm: $(SRC) $(VENDOR) $(HDR)
	$(CC) $(CFLAGS) $(WARN) -Wno-shorten-64-to-32 $(DEFS) -o $@ $(SRC) $(VENDOR)

universal: agentswarm.com
agentswarm.com: $(SRC) $(VENDOR) $(HDR)
	$(COSMOCC) -mclang -Os -std=gnu17 -Wall $(DEFS) -o $@ $(SRC) $(VENDOR)

build/%.o: vendor/%.c
	@mkdir -p build
	$(CC) -O2 -w -c -o $@ $<
VOBJ = build/monocypher.o build/monocypher-ed25519.o

build/agentswarm-asan: $(SRC) $(VOBJ) $(HDR)
	$(CC) $(SAN) $(WARN) $(DEFS) -o $@ $(SRC) $(VOBJ)
build/unit: test/unit.c $(CORE) $(VOBJ) $(HDR)
	$(CC) $(SAN) $(WARN) $(DEFS) -o $@ test/unit.c $(CORE) $(VOBJ)
FUZZED = $(filter-out src/node.c src/main.c,$(SRC))
build/fuzz: test/fuzz.c src/node.c $(FUZZED) $(VOBJ) $(HDR)
	$(CC) -O1 -g -fsanitize=fuzzer,address,undefined $(DEFS) -o $@ test/fuzz.c $(FUZZED) $(VOBJ)

test: build/unit build/agentswarm-asan
	./build/unit
	python3 test/network.py ./build/agentswarm-asan
fuzz: build/fuzz
	@mkdir -p build/corpus
	./build/fuzz -jobs=0 -max_total_time=20 -max_len=2048 build/corpus test/seeds
clean:
	rm -rf build agentswarm agentswarm.com agentswarm.com.dbg agentswarm.aarch64.elf
.PHONY: universal test fuzz clean
