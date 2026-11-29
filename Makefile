PREFIX ?= $(HOME)/.local
PLUGINDIR ?= $(PREFIX)/lib/deadbeef

PKGS = gtk+-3.0 jansson libcurl
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu99 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS))

TARGET = ddb_discogs.so

all: $(TARGET)

$(TARGET): discogs.c
	$(CC) $(CFLAGS) -shared -o $@ $< $(LDFLAGS) $(LDLIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PLUGINDIR)/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(PLUGINDIR)/$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all install uninstall clean
