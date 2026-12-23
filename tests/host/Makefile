# Host unit test of the stream core (dsStream.c, no task and no socket).
# Run: make -C tests/host
# With sanitizers: make -C tests/host clean run CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all"
CC     ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -Werror -O2 -g
CPPFLAGS += -DDS_STREAM_HOST_TEST -Imock -I../../include

test_stream: test_stream.c ../../src/dsStream.c ../../include/dsStream.h ../../include/ds_default_config.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_stream.c ../../src/dsStream.c

# Board simulator for the PC (real UDP socket, synthetic 48 kHz source)
sim_board: sim_board.c ../../src/dsStream.c ../../include/dsStream.h ../../include/ds_default_config.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ sim_board.c ../../src/dsStream.c

run: test_stream
	./test_stream

clean:
	rm -f test_stream sim_board

.PHONY: run clean
.DEFAULT_GOAL := run
