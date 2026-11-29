ifeq ($(CC),cc)
CC=$(lastword $(subst /, ,$(shell readlink -f `which cc`)))
endif

ifeq ($(findstring gcc,$(CC)),gcc)
CFLAGS  += -Wno-deprecated-declarations -Wno-format-truncation -Wno-stringop-truncation 
LDFLAGS += -s
else
CFLAGS += -fno-temp-file
endif

PLATFORM ?= $(firstword $(subst -, ,$(CC)))
HOST ?= $(word 2, $(subst -, ,$(CC)))

ifneq ($(HOST),macos)
ifneq ($(HOST),solaris)
LINKSTATIC = -static -latomic
else
LDFLAGS += -lssp
endif
endif

BASE              = ..
CORE              = $(BASE)/bin/airupnp-$(HOST)
ENABLE_AIRPLAY2  ?= 0
# feature-off objects live in a separate directory: a disabled build must
# never reuse objects compiled with -DRECEIVER_AIRPLAY2_ENABLED
BUILDDIR          = $(dir $(CORE))$(HOST)/$(PLATFORM)$(if $(filter 1,$(ENABLE_AIRPLAY2)),,-noap2)
EXECUTABLE        = $(CORE)-$(PLATFORM)
EXECUTABLE_STATIC = $(EXECUTABLE)-static

SRC             = src
COMMON		= $(BASE)/common
TOOLS		= $(COMMON)/crosstools/src
RAOP		= $(COMMON)/libraop/targets
MDNS		= $(COMMON)/libmdns/targets
#VALGRIND	= $(BASE)/valgrind
PUPNP 		= $(COMMON)/libpupnp/targets/$(HOST)/$(PLATFORM)
CODECS		= $(COMMON)/libcodecs/targets
OPENSSL		= $(COMMON)/libopenssl/targets/$(HOST)/$(PLATFORM)

DEFINES 	+= -DNDEBUG -D_GNU_SOURCE -DUPNP_STATIC_LIB -DRECEIVER_CLASSIC_ENABLED$(if $(filter 1,$(ENABLE_AIRPLAY2)), -DRECEIVER_AIRPLAY2_ENABLED,)
CFLAGS  	+= -Wall -fPIC -ggdb -O2 $(DEFINES) -fdata-sections -ffunction-sections
LDFLAGS 	+= -lpthread -ldl -lm -L.

vpath %.c $(TOOLS):$(SRC):$(COMMON)

INCLUDE = -I$(OPENSSL)/include \
	  -I$(COMMON) \
		  -I$(CODECS)/include/flac -I$(CODECS)/include/shine \
		  -I$(CODECS)/include/addons \
		  -I$(TOOLS) \
		  -I$(SRC)/inc \
		  -I$(RAOP)/include \
		  -I$(PUPNP)/include/upnp -I$(PUPNP)/include/ixml -I$(PUPNP)/include/addons \
		  -I$(MDNS)/include/mdnssvc -I$(MDNS)/include/mdnssd

DEPS	= $(SRC)/airupnp.h $(LIBRARY) $(LIBRARY_STATIC)

SOURCES = avt_util.c airupnp.c mr_util.c config_upnp.c  \
	  receiver.c receiver_classic.c receiver_airplay2_util.c \
	  $(if $(filter 1,$(ENABLE_AIRPLAY2)),receiver_airplay2.c stream_source.c playout_clock.c) \
	  cross_util.c cross_log.c cross_net.c cross_thread.c platform.c

SOURCES_LIBS = cross_ssl.c

OBJECTS		= $(patsubst %.c,$(BUILDDIR)/%.o,$(SOURCES) $(SOURCES_LIBS))
OBJECTS_STATIC 	= $(patsubst %.c,$(BUILDDIR)/%.o,$(SOURCES)) $(patsubst %.c,$(BUILDDIR)/%-static.o,$(SOURCES_LIBS))

LIBRARY	= $(RAOP)/$(HOST)/$(PLATFORM)/libraop.a \
			$(PUPNP)/libpupnp.a \
			$(CODECS)/$(HOST)/$(PLATFORM)/libcodecs.a \
			$(MDNS)/$(HOST)/$(PLATFORM)/libmdns.a

LIBRARY_STATIC = $(LIBRARY) $(OPENSSL)/libopenssl.a

all: directory $(EXECUTABLE) $(EXECUTABLE_STATIC)

# FORCE: switching ENABLE_AIRPLAY2 must relink the shared target even
# though each mode keeps its own object directory; mtime stamps are not
# reliable here (same-second builds compare equal under BSD make)
$(EXECUTABLE): $(OBJECTS) FORCE
	$(CC) $(OBJECTS) $(LIBRARY) $(CFLAGS) $(LDFLAGS) -o $@
ifeq ($(HOST),macos)
	rm -f $(CORE)
	lipo -create -output $(CORE) $$(ls $(CORE)* | grep -v '\-static')
endif

$(EXECUTABLE_STATIC): $(OBJECTS_STATIC) FORCE
	$(CC) $(OBJECTS_STATIC) $(LIBRARY_STATIC) $(CFLAGS) $(LDFLAGS) $(LINKSTATIC) -o $@
ifeq ($(HOST),macos)
	rm -f $(CORE)-static
	lipo -create -output $(CORE)-static $(CORE)-*-static
endif

$(OBJECTS) $(OBJECTS_STATIC): $(DEPS)

FORCE:
.PHONY: FORCE

directory:
	@mkdir -p $(BUILDDIR)

$(BUILDDIR)/%.o : %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $< -c -o $@

$(BUILDDIR)/%-static.o : %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -DSSL_STATIC_LIB $(INCLUDE) $< -c -o $(BUILDDIR)/$*-static.o

clean:
	rm -f $(OBJECTS) $(EXECUTABLE) $(OBJECTS_STATIC) $(EXECUTABLE_STATIC) $(CORE) $(CORE)-static
