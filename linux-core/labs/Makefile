CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -Werror -g
BIN_DIR := bin

C_BINS := \
	$(BIN_DIR)/01_syscall_inspect \
	$(BIN_DIR)/02_elf_memory_layout \
	$(BIN_DIR)/03_fork_cow_zombie \
	$(BIN_DIR)/04_mmap_pagefault \
	$(BIN_DIR)/05_fd_dup_io_modes \
	$(BIN_DIR)/06_signal_pipe_futex \
	$(BIN_DIR)/07_epoll_reactor

.PHONY: all test clean

all: $(C_BINS)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(BIN_DIR)/01_syscall_inspect: 01_syscall_inspect.c | $(BIN_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BIN_DIR)/02_elf_memory_layout: 02_elf_memory_layout.c | $(BIN_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BIN_DIR)/03_fork_cow_zombie: 03_fork_cow_zombie.c | $(BIN_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BIN_DIR)/04_mmap_pagefault: 04_mmap_pagefault.c | $(BIN_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BIN_DIR)/05_fd_dup_io_modes: 05_fd_dup_io_modes.c | $(BIN_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BIN_DIR)/06_signal_pipe_futex: 06_signal_pipe_futex.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -pthread $< -o $@

$(BIN_DIR)/07_epoll_reactor: 07_epoll_reactor.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -pthread $< -o $@

test: all
	@set -e; \
	for prog in $(C_BINS); do \
		echo "============================================================"; \
		echo "RUNNING $$prog"; \
		echo "============================================================"; \
		$$prog; \
	done; \
	echo "============================================================"; \
	echo "RUNNING python3 08_proc_inspector.py"; \
	echo "============================================================"; \
	python3 08_proc_inspector.py; \
	echo "============================================================"; \
	echo "ALL LABS PASSED!"

clean:
	rm -rf $(BIN_DIR)
