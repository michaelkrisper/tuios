CFLAGS ?= -O2 -Wall -Wextra
PREFIX ?= $(HOME)/.local
USAGE_LIBS = -lssl -lcrypto -lm

all: swaybar-status claude-usage early-init

swaybar-status: src/swaybar-status.c
	$(CC) $(CFLAGS) -o $@ $<

claude-usage: src/claude-usage.c
	$(CC) $(CFLAGS) -o $@ $< $(USAGE_LIBS)

# Runs before systemd and belongs to root, so "make install" leaves it alone (SETUP.md).
early-init: src/early-init.c
	$(CC) $(CFLAGS) -o $@ $<

TESTS = test_swaybar_status test_claude_usage

test_swaybar_status: tests/test_swaybar_status.c src/swaybar-status.c tests/check.h
	$(CC) $(CFLAGS) -o $@ $<

test_claude_usage: tests/test_claude_usage.c src/claude-usage.c tests/check.h
	$(CC) $(CFLAGS) -o $@ $< $(USAGE_LIBS)

test: $(TESTS)
	@for t in $(TESTS); do ./$$t || exit 1; done

# swaybar does not restart status_command by itself -- after copying, have it
# restarted via "swaymsg reload".
install: all
	install -Dm755 -t $(PREFIX)/bin swaybar-status claude-usage
	-swaymsg reload

clean:
	rm -f swaybar-status claude-usage early-init $(TESTS)

.PHONY: all test install clean
