FUSE_CFLAGS  := $(shell pkg-config --cflags fuse3)
FUSE_LIBS    := $(shell pkg-config --libs   fuse3)
CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -g -D_FILE_OFFSET_BITS=64 -DFUSE_USE_VERSION=35 \
          $(FUSE_CFLAGS) -MMD -MP
LDFLAGS = $(FUSE_LIBS) -lpthread -lisal

BUILD_NUM := $(shell git rev-list --count HEAD 2>/dev/null || echo 0)
VERSION   := v0.01.$(shell printf '%04d' $(BUILD_NUM))

# Main sources (everything except the auto-generated version.c)
SRC_SRCS = src/main.c src/config.c src/state.c src/alloc.c \
           src/metadata.c src/fuse_ops.c src/parity.c src/journal.c \
           src/lr_hash.c src/lr_list.c src/rebuild.c src/ctrl.c \
           src/lock.c src/intent.c src/drive.c src/import.c \
           src/log.c src/dcall.c src/sums.c
OBJS = $(SRC_SRCS:.c=.o)
DEPS = $(OBJS:.o=.d) src/version.d

all: liveraid

liveraid: $(OBJS) src/version.o
	$(CC) -o $@ $^ $(LDFLAGS)

# version.c is looked at on every make and rewritten only when the commit
# count has changed, so the build number follows the commits without a
# relink when nothing changed.
src/version.c: FORCE
	@printf 'const char lr_version[] = "%s";\n' $(VERSION) > $@.tmp; \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; \
	else mv $@.tmp $@; echo "  version  $(VERSION)"; fi

.PHONY: FORCE all test tsan clean install uninstall
FORCE:

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

# A ThreadSanitizer build for stress runs, not installed:
#   make tsan && LIVERAID_BIN=$PWD/liveraid-tsan bash tests/integration.sh
# Races are reported on the daemon's stderr (/tmp/lrt/liveraid.log).
tsan: liveraid-tsan

liveraid-tsan: $(SRC_SRCS) src/version.c $(wildcard src/*.h)
	$(CC) $(filter-out -O2 -MMD -MP,$(CFLAGS)) -O1 -fsanitize=thread \
	      -o $@ $(filter %.c,$^) $(LDFLAGS)

clean:
	rm -f $(OBJS) src/version.o $(DEPS) src/version.c src/version.c.tmp \
	      liveraid liveraid-tsan $(TEST_BINS)

PREFIX ?= /usr/local
install: liveraid
	install -D -m 0755 liveraid $(DESTDIR)$(PREFIX)/bin/liveraid
	install -D -m 0644 liveraid.conf.example \
	        $(DESTDIR)$(PREFIX)/share/doc/liveraid/liveraid.conf.example

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/liveraid
	rm -rf $(DESTDIR)$(PREFIX)/share/doc/liveraid

-include $(DEPS)

# ------------------------------------------------------------------ #
# Tests                                                               #
# ------------------------------------------------------------------ #

TEST_CFLAGS  = -O2 -Wall -Wextra -g -D_FILE_OFFSET_BITS=64 -Isrc
TEST_LDFLAGS = -lpthread

TEST_BINS = tests/test_alloc tests/test_hash tests/test_list \
            tests/test_state tests/test_metadata tests/test_config \
            tests/test_journal tests/test_parity tests/test_lock \
            tests/test_intent tests/test_dcall tests/test_rebuild \
            tests/test_ctrl tests/test_oom

# A header change rebuilds the tests too (struct layouts, inline helpers).
$(TEST_BINS): $(wildcard src/*.h) tests/test_harness.h

tests/test_alloc: tests/test_alloc.c src/alloc.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^)

tests/test_hash: tests/test_hash.c src/lr_hash.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^)

tests/test_list: tests/test_list.c src/lr_list.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^)

tests/test_state: tests/test_state.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS)

tests/test_metadata: tests/test_metadata.c src/metadata.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS)

tests/test_config: tests/test_config.c src/config.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^)

tests/test_journal: tests/test_journal.c src/journal.c src/parity.c src/metadata.c src/intent.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c src/sums.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS) -lisal

tests/test_parity: tests/test_parity.c src/parity.c src/journal.c src/metadata.c src/intent.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c src/sums.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS) -lisal

tests/test_lock: tests/test_lock.c src/lock.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS)

tests/test_intent: tests/test_intent.c src/intent.c src/metadata.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS)

tests/test_dcall: tests/test_dcall.c src/dcall.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS)

tests/test_rebuild: tests/test_rebuild.c src/rebuild.c src/parity.c src/journal.c src/metadata.c src/intent.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c src/config.c src/lock.c src/sums.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS) -lisal

tests/test_ctrl: tests/test_ctrl.c src/ctrl.c src/import.c src/parity.c src/journal.c src/metadata.c src/intent.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c src/sums.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS) -lisal

# Replaces malloc to make allocations fail: not with the sanitizers.
tests/test_oom: tests/test_oom.c src/metadata.c src/state.c src/alloc.c src/lr_hash.c src/lr_list.c src/drive.c src/dcall.c
	$(CC) $(TEST_CFLAGS) -o $@ $(filter %.c,$^) $(TEST_LDFLAGS)

test: $(TEST_BINS)
	@rc=0; for t in $(TEST_BINS); do $$t || rc=1; done; exit $$rc

