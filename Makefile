DOVECOT_INCLUDE ?= /usr/include/dovecot
MODULEDIR ?= /usr/lib/dovecot/modules
SUBMIT ?= /usr/local/libexec/xoutbox-submit
PLUGIN = lib90_xoutbox_plugin.so
CFLAGS ?= -O2 -g

.PHONY: all clean install test FORCE
all: $(PLUGIN)

$(PLUGIN): xoutbox.c Makefile FORCE
	$(CC) $(CPPFLAGS) -isystem $(DOVECOT_INCLUDE) -DHAVE_CONFIG_H -D_GNU_SOURCE -Dtypeof=__typeof__ \
		-DXOUTBOX_SUBMIT='"$(SUBMIT)"' $(CFLAGS) -std=c99 -Wall -Wextra \
		-fPIC -shared $(LDFLAGS) -o $@ $<

install: $(PLUGIN)
	install -D -m 755 $(PLUGIN) $(DESTDIR)$(MODULEDIR)/$(PLUGIN)

test:
	sh tests/run.sh

clean:
	rm -f $(PLUGIN)
