# CellTV for PlayStation 3. Needs the ps3dev toolchain with PSL1GHT; see docs/BUILDING.md.
ifeq ($(strip $(PSL1GHT)),)
$(error "Please set PSL1GHT and PS3DEV in your environment")
endif
TITLE     := CellTV
APPID     := CLTV00001
CONTENTID := UP0001-$(APPID)_00-0000000000000000
ICON0     := $(CURDIR)/data/ICON0.PNG
TARGET    := celltv
PKGFILES  := $(CURDIR)/build/extra
BUILDDIR  := $(CURDIR)/build/ps3
include $(PSL1GHT)/ppu_rules

# Where the updater looks for new versions. GitHub Actions sets this to the repository it runs in.
UPDATE_REPO ?= icyreimu/CellTV

# both made by tools/get-deps.sh
FFMPEG  ?= $(CURDIR)/deps/ffmpeg-ps3
MBEDTLS ?= $(CURDIR)/deps/mbedtls
B       := $(BUILDDIR)
FLAGS   := -O2 -Wall -Wno-format-truncation -mcpu=cell $(MACHDEP) -fno-strict-aliasing -D_GNU_SOURCE \
           -DAPPID_STR='"$(APPID)"' -DUPDATE_REPO='"$(UPDATE_REPO)"' -DMBEDTLS_CONFIG_FILE='"mbedtls_celltv.h"' -Isrc -I$(MBEDTLS)/include -I$(FFMPEG)/include $(LIBPSL1GHT_INC)
SRC     := $(wildcard src/*.c)
OBJ     := $(SRC:src/%.c=$(B)/%.o) $(B)/cacert_pem.o $(B)/font_ttf.o
TLSOBJ  := $(patsubst $(MBEDTLS)/library/%.c,$(B)/tls/%.o,$(wildcard $(MBEDTLS)/library/*.c))
LIBS    := -L$(FFMPEG)/lib -lavformat -lavcodec -lavutil -lvdec -lnet -lsysmodule -lrsx -lgcm_sys -laudio -lio -lsysutil -lrt -llv2 -lm

.PHONY: all clean extra release
.SECONDARY:
all: extra $(B)/celltv.pkg
release: all
	sh tools/release.sh $(B)
extra:
	mkdir -p $(PKGFILES)/USRDIR && cp LICENSE NOTICE.md $(PKGFILES)/USRDIR/
$(B)/%.o: src/%.c src/celltv.h | $(B)/tls
	$(CC) $(FLAGS) -c $< -o $@
# it calculates with numbers from strangers, which may be absurd: let them wrap around
$(B)/dash.o: FLAGS += -fwrapv
$(B)/tls/%.o: $(MBEDTLS)/library/%.c src/mbedtls_celltv.h | $(B)/tls
	$(CC) $(FLAGS) -c $< -o $@
$(B)/cacert_pem.c: data/cacert.pem | $(B)/tls
	$(call embed,cacert_pem)
$(B)/font_ttf.c: data/font.ttf | $(B)/tls
	$(call embed,font_ttf)
$(B)/%.o: $(B)/%.c
	$(CC) $(FLAGS) -c $< -o $@
$(B)/tls:
	mkdir -p $@
# plain files: never let make's built-in rules try to create them
data/font.ttf data/cacert.pem: ;
define embed
	{ echo "const unsigned char $(1)[] __attribute__((aligned(16))) = {"; od -v -An -tx1 $< | sed 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g'; echo "}; const unsigned int $(1)_size = sizeof $(1);"; } > $@
endef
# as a library, so that only what is needed gets into the program
$(B)/libtls.a: $(TLSOBJ)
	rm -f $@ && $(AR) rcs $@ $^
$(B)/celltv.elf: $(OBJ) $(B)/libtls.a
	$(CC) $(MACHDEP) $^ $(LIBS) -o $@
$(B)/celltv.self: $(B)/celltv.elf
clean:
	rm -rf $(B)
