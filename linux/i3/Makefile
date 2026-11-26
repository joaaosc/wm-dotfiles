CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra

TARGETS = caps-guard clip-manager input-helper

.PHONY: all clean install

all: $(TARGETS)

caps-guard: src/caps_guard.c
	$(CC) $(CFLAGS) -o $@ $< -lX11

clip-manager: src/clip_manager.c
	$(CC) $(CFLAGS) -o $@ $< -lX11 -lXfixes

input-helper: src/input_helper.c
	$(CC) $(CFLAGS) -o $@ $< -lX11 -lXi -lXtst

install: all
	install -d "$(HOME)/.config/i3"
	install -m 755 $(TARGETS) "$(HOME)/.config/i3/"

clean:
	rm -f $(TARGETS)
