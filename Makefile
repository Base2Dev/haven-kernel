CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -g -Iinclude -I.
LDFLAGS :=

ifeq ($(ASAN),1)
CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
endif

BUILD_DIR := build

SCHED_SRCS := sched/sched.c sched/policy.c
CLEAN_SRCS := clean/clean.c clean/clean_scan.c clean/clean_impact.c clean/sha256.c
STUB_SRCS  := tests/stubs.c

SCHED_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SCHED_SRCS))
CLEAN_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(CLEAN_SRCS))
STUB_OBJS  := $(patsubst %.c,$(BUILD_DIR)/%.o,$(STUB_SRCS))

.PHONY: all standalone-sched standalone-clean standalone-unit standalone-integration tools bench-sched test test-unit test-sched test-clean test-integration clean format

all: standalone-sched standalone-clean standalone-unit standalone-integration tools bench-sched

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

standalone-unit: $(BUILD_DIR)/sched/policy.o $(BUILD_DIR)/clean/sha256.o $(STUB_OBJS) $(BUILD_DIR)/tests/test_unit_portable.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_unit_portable $(LDFLAGS)

standalone-sched: $(SCHED_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/test_sched.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_sched $(LDFLAGS)

standalone-clean: $(CLEAN_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/test_clean.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_clean $(LDFLAGS)

standalone-integration: $(SCHED_OBJS) $(CLEAN_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/test_integration_smoke.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_integration_smoke $(LDFLAGS)

bench-sched: $(SCHED_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/bench_sched.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/bench_sched $(LDFLAGS)

tools: $(BUILD_DIR)/cpu_burn $(BUILD_DIR)/io_burn $(BUILD_DIR)/fake_events

$(BUILD_DIR)/cpu_burn: tools/cpu_burn.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/io_burn: tools/io_burn.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/fake_events: tools/fake_events.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

test-unit: standalone-unit
	./$(BUILD_DIR)/test_unit_portable

test-sched: standalone-sched tools
	./$(BUILD_DIR)/test_sched

test-clean: standalone-clean
	./$(BUILD_DIR)/test_clean

test-integration: standalone-integration tools
	./$(BUILD_DIR)/test_integration_smoke

test: test-unit test-sched test-clean test-integration

format:
	clang-format -i include/*.h sched/*.h sched/*.c clean/*.h clean/*.c tools/*.c tests/*.c undo/*.h

clean:
	rm -rf $(BUILD_DIR)
