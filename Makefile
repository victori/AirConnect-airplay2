# Top-level convenience wrapper: run ./configure first (writes config.mk),
# then `make` to build both applications. Per-app Makefiles include
# config.mk themselves; command-line variables still override.

.PHONY: all aircast airupnp test clean distclean check

all: check aircast airupnp

# runtime guard: BSD make aborts on the per-app Makefiles' GNU functions
# with unreadable parse errors, so catch it here with an actionable message
check:
	@$(MAKE) --version 2>/dev/null | grep -q GNU || \
	{ echo "GNU make required - on FreeBSD/Solaris run: gmake" >&2; exit 1; }

aircast: check
	$(MAKE) -C aircast

airupnp: check
	$(MAKE) -C airupnp

test: check
	$(MAKE) -C tests run

clean:
	$(MAKE) -C aircast clean
	$(MAKE) -C airupnp clean
	$(MAKE) -C tests clean

distclean: clean
	rm -f config.mk
