# Top-level convenience wrapper: run ./configure first (writes config.mk),
# then `make` to build both applications. Per-app Makefiles include
# config.mk themselves; command-line variables still override.

.PHONY: all aircast airupnp test clean distclean

all: aircast airupnp

aircast:
	$(MAKE) -C aircast

airupnp:
	$(MAKE) -C airupnp

test:
	$(MAKE) -C tests run

clean:
	$(MAKE) -C aircast clean
	$(MAKE) -C airupnp clean
	$(MAKE) -C tests clean

distclean: clean
	rm -f config.mk
