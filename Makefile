# Native build. Host test: `make test`. Printer (static MIPS): `make mips TC=/path/to/mips-xburst2-linux-toolchain-r6.0.0`
# (writes bin/macro-importer, which is committed and shipped with the plugin).
CC ?= cc
WARN := -Wall -Wextra -Werror -std=c11 -D_DEFAULT_SOURCE -D_GNU_SOURCE
SRC := src/macro_importer.c third_party/cjson/cJSON.c
INC := -Ithird_party

.PHONY: host mips test clean
host: build/macro-importer
build/macro-importer: $(SRC)
	@mkdir -p build
	$(CC) $(WARN) -O2 $(INC) -o $@ src/macro_importer.c third_party/cjson/cJSON.c -lm

mips:
	@test -n "$(TC)" || { echo "usage: make mips TC=<toolchain dir>"; exit 1; }
	@mkdir -p bin
	PATH=$(TC)/bin:$$PATH mips-xburst2-linux-gnu-gcc $(WARN) -Os -march=mips32r2 $(INC) -static -o bin/macro-importer src/macro_importer.c third_party/cjson/cJSON.c -lm
	PATH=$(TC)/bin:$$PATH mips-xburst2-linux-gnu-strip -s bin/macro-importer
	file bin/macro-importer

test: host
	python3 -I tests/run.py $(CURDIR)/build/macro-importer

clean:
	rm -rf build
