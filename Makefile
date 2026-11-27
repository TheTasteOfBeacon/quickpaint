# Quick Paint
#   make && sudo make install                       (installs to /usr/local)
#   make PREFIX=$HOME/.local && make PREFIX=$HOME/.local install   (per user, no sudo)
#   packaging: make PREFIX=/usr && make PREFIX=/usr DESTDIR="$pkgdir" install

APP       = quickpaint
ID        = io.github.TheTasteOfBeacon.QuickPaint
PREFIX   ?= /usr/local
DESTDIR  ?=
LOCALEDIR = $(PREFIX)/share/locale
LINGUAS   = $(basename $(notdir $(wildcard po/*.po)))

CFLAGS   ?= -O2 -pipe
CFLAGS   += -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
            -DGETTEXT_PACKAGE=\"$(APP)\" -DLOCALEDIR=\"$(LOCALEDIR)\" $(shell pkg-config --cflags gtk4)
LDLIBS   += $(shell pkg-config --libs gtk4) -lm

all: $(APP) $(LINGUAS:%=po/%.mo)

$(APP): $(APP).c
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

po/%.mo: po/%.po
	msgfmt --check -o $@ $<

# Refresh the template and merge it into every translation
pot:
	xgettext --from-code=UTF-8 -k_ -kN_ --package-name="Quick Paint" -o po/$(APP).pot $(APP).c
	for l in $(LINGUAS); do msgmerge -q -U --backup=none po/$$l.po po/$(APP).pot; done

install: all
	install -Dm755 $(APP) "$(DESTDIR)$(PREFIX)/bin/$(APP)"
	install -Dm644 data/$(ID).desktop "$(DESTDIR)$(PREFIX)/share/applications/$(ID).desktop"
	install -Dm644 data/$(ID).svg "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(ID).svg"
	for l in $(LINGUAS); do \
	  install -Dm644 po/$$l.mo "$(DESTDIR)$(LOCALEDIR)/$$l/LC_MESSAGES/$(APP).mo"; done

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/$(APP)" "$(DESTDIR)$(PREFIX)/share/applications/$(ID).desktop" \
	      "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(ID).svg"
	for l in $(LINGUAS); do rm -f "$(DESTDIR)$(LOCALEDIR)/$$l/LC_MESSAGES/$(APP).mo"; done

clean:
	rm -f $(APP) po/*.mo

.PHONY: all pot install uninstall clean
