# gizlet-card
#
#   make            this machine (build/native/gizlet-card)
#   make macos      universal arm64 + x86_64, macOS 14+ (build/macos/gizlet-card-macos)
#   make windows    x86_64 MinGW-w64 cross build (build/windows/gizlet-card-windows-x64.exe)
#   make test       scripts/test.sh against build/native/gizlet-card
#   make clean
# V=1 shows the commands.

TARGET ?= native
Q := $(if $(filter 1,$(V)),,@)

E2FS := third_party/e2fsprogs
EXT2FS_SRC := $(addprefix $(E2FS)/lib/ext2fs/,alloc.c alloc_sb.c alloc_stats.c \
	alloc_tables.c badblocks.c bitmaps.c bitops.c blkmap64_ba.c blkmap64_rb.c \
	blknum.c block.c bmap.c check_desc.c closefs.c crc16.c crc32c.c csum.c \
	dir_iterate.c dirblock.c dirhash.c expanddir.c ext2_err.c ext_attr.c \
	extent.c fallocate.c fileio.c freefs.c gen_bitmap.c gen_bitmap64.c \
	get_num_dirs.c hashmap.c i_block.c ind_block.c inline.c \
	inline_data.c inode.c io_manager.c link.c lookup.c mkdir.c mkjournal.c \
	mmp.c namei.c newdir.c nls_utf8.c openfs.c orphan.c punch.c rbtree.c \
	read_bb.c rw_bitmaps.c sha512.c symlink.c unlink.c valid_blk.c)
ET_SRC := $(addprefix $(E2FS)/lib/et/,com_err.c com_right.c error_message.c \
	et_name.c init_et.c)
JOURNAL_SRC := $(E2FS)/e2fsck/recovery.c $(E2FS)/e2fsck/revoke.c src/journal.c
APP_SRC := src/main.c src/util.c src/disk.c src/host.c src/card.c src/fsx.c \
	src/names.c src/sha256.c src/op_info.c src/op_stage.c src/op_files.c \
	src/op_grow.c src/exfat.c src/op_install.c src/json.c src/ustr.c src/zip.c \
	src/dirblk.c src/stubs.c
THIRD_SRC := third_party/cjson/cJSON.c third_party/utf8proc/utf8proc.c \
	third_party/miniz/miniz.c

CPPFLAGS := -Iconfig -I$(E2FS)/lib -I$(E2FS)/e2fsck -Ithird_party/cjson \
	-Ithird_party/utf8proc -Ithird_party/miniz -DUTF8PROC_STATIC \
	-DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_APIS \
	-DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES -D_GNU_SOURCE \
	-D_FILE_OFFSET_BITS=64
CFLAGS := -std=gnu11 -O2 -g0
WARN := -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
LDFLAGS :=
LDLIBS :=

ifeq ($(TARGET),native)
  CC ?= cc
  OUT := build/native/gizlet-card
else ifeq ($(TARGET),macos)
  CC := clang
  CFLAGS += -arch arm64 -arch x86_64 -mmacosx-version-min=14.0
  LDFLAGS += -arch arm64 -arch x86_64 -mmacosx-version-min=14.0
  OUT := build/macos/gizlet-card-macos
else ifeq ($(TARGET),windows)
  CC := x86_64-w64-mingw32-gcc
  CPPFLAGS += -Iconfig/mingw -D__USE_MINGW_ANSI_STDIO=1 -D_WIN32_WINNT=0x0A00
  LDFLAGS += -static -static-libgcc -municode
  OUT := build/windows/gizlet-card-windows-x64.exe
else
  $(error unknown TARGET $(TARGET))
endif

OBJDIR := build/$(TARGET)/obj
obj = $(addprefix $(OBJDIR)/,$(1:.c=.o))
E2FS_OBJ := $(call obj,$(EXT2FS_SRC) $(ET_SRC))
JOURNAL_OBJ := $(call obj,$(JOURNAL_SRC))
APP_OBJ := $(call obj,$(APP_SRC))
THIRD_OBJ := $(call obj,$(THIRD_SRC))
ALL_OBJ := $(E2FS_OBJ) $(JOURNAL_OBJ) $(APP_OBJ) $(THIRD_OBJ)

.PHONY: all macos windows test clean

all: $(OUT)

macos:
	$(MAKE) TARGET=macos

windows:
	$(MAKE) TARGET=windows

$(OUT): $(ALL_OBJ)
	@mkdir -p $(dir $@)
	@echo "  LD    $@"
	$(Q)$(CC) $(LDFLAGS) -o $@ $(ALL_OBJ) $(LDLIBS)

# Vendored code: upstream's warnings are upstream's.
$(E2FS_OBJ) $(THIRD_OBJ): $(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	@echo "  CC    $<"
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) -w -c -o $@ $<

# Journal replay: e2fsck's recovery code with debugfs' glue (DEBUGFS).
$(JOURNAL_OBJ): $(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	@echo "  CC    $<"
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) -DDEBUGFS -w -c -o $@ $<

$(APP_OBJ): $(OBJDIR)/%.o: %.c src/gc.h config/config.h
	@mkdir -p $(dir $@)
	@echo "  CC    $<"
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c -o $@ $<

test: all
	scripts/test.sh build/native/gizlet-card

clean:
	rm -rf build
