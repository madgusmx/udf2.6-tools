# Makefile for udf2.6-tools: udf26fs (FUSE driver), mkudf26 and helper tools.
# Build with ./build.sh, which also checks that the build is coherent.

# ============================================================================
# Configuration
# ============================================================================

# Project information
PROJECT_NAME := udf2.6-tools
VERSION := 0.5.30

# Compiler and tools
CC := gcc
# (SuSE 8.0 and 7.3: their gcc is 2.95, too old for C99, with a gcc 3.0 in the package gcc30)
ifneq ($(filter 2.%,$(shell $(CC) -dumpversion 2>/dev/null)),)
CC := $(firstword $(wildcard /opt/experimental/bin/gcc /usr/bin/gcc-3.0 /usr/bin/gcc30) gcc)
endif
AR := ar
LD := $(CC)
INSTALL := install

# Directories
SRC_DIR := src
INC_DIR := include
BUILD_DIR := build
OBJ_DIR := $(BUILD_DIR)/obj
BIN_DIR := $(BUILD_DIR)/bin
LIB_DIR := $(BUILD_DIR)/lib
TEST_DIR := tests
TOOL_DIR := tools
DOC_DIR := docs

# Installation directories
PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
MANDIR := $(PREFIX)/share/man
DOCDIR := $(PREFIX)/share/doc/$(PROJECT_NAME)

# pkg-config for FUSE
PKG_CONFIG ?= $(shell command -v pkg-config >/dev/null 2>&1 && echo pkg-config || echo false)
# libfuse 3, or 2 (2.5 on) where there is no other (Debian 9 and older)
FUSE_PKG := $(shell $(PKG_CONFIG) --exists fuse3 && echo fuse3 || echo fuse)

# ============================================================================
# Compiler Flags
# ============================================================================

# Include paths
INCLUDES := -I$(INC_DIR) $(shell $(PKG_CONFIG) --cflags $(FUSE_PKG) 2>/dev/null)

# Base compiler flags (gcc before 4.7, Debian 6 and older: no C11; what is used of it is in gnu99 there)
STD := $(shell echo 'int x;' | $(CC) -std=c11 -fsyntax-only -x c - >/dev/null 2>&1 && echo c11 || echo gnu99)
WEXTRA := $(shell echo 'int x;' | $(CC) -Wextra -fsyntax-only -x c - >/dev/null 2>&1 && echo -Wextra)      # (gcc 3.4)
CFLAGS := -std=$(STD) -Wall $(WEXTRA) $(if $(filter 2.% 3.%,$(shell $(CC) -dumpversion)),,-pedantic) -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE -MMD -MP
ifeq ($(STD),gnu99)
CFLAGS += $(shell echo 'int x;' | $(CC) -Wno-missing-field-initializers -fsyntax-only -x c - >/dev/null 2>&1 && echo -Wno-missing-field-initializers) -Wno-unused-value      # (those compilers warn of {0}, of named members and of an atomic_fetch_sub alone)
endif
CFLAGS += $(INCLUDES)
CFLAGS += -DUDF_VERSION='"$(VERSION)"'
# libfuse's interface: that of 3.12, the one before (3.2 to 3.11), that of 2, or of its 2.5
CFLAGS += -DFUSE_USE_VERSION=$(shell $(PKG_CONFIG) --atleast-version=3.12 $(FUSE_PKG) 2>/dev/null && echo 312 || { $(PKG_CONFIG) --atleast-version=3 $(FUSE_PKG) 2>/dev/null && echo 32 || { $(PKG_CONFIG) --atleast-version=2.6 $(FUSE_PKG) 2>/dev/null && echo 26 || echo 25; }; })

HASH := \#
# a <stdatomic.h> of our own for compilers without it (gcc before 4.9: Debian 7 and older)
ifneq ($(shell echo '$(HASH)include <stdatomic.h>' | $(CC) -E -x c - >/dev/null 2>&1 && echo yes),yes)
CFLAGS += -I$(INC_DIR)/compat
endif

# and accept4, pipe2, SOCK_CLOEXEC for glibc before 2.10 (Debian 5 and older)
ifeq ($(shell printf '$(HASH)include <sys/socket.h>\nint x = SOCK_CLOEXEC;\n' | $(CC) -D_GNU_SOURCE -fsyntax-only -x c - >/dev/null 2>&1 && echo yes),)
CFLAGS += -include $(INC_DIR)/compat/oldlibc.h $(shell grep -qs pthread_condattr_setclock /usr/include/pthread.h /usr/include/nptl/pthread.h || echo -DUDF_NO_CONDCLOCK)
# a __thread variable compiles with the gcc 3.3 of SuSE 8, and crashes: it has to be run
T := $(BUILD_DIR)/tls-test
CFLAGS += $(shell mkdir -p $(BUILD_DIR); echo 'static __thread int x; int main(void) { x = 1; return x - 1; }' | $(CC) -x c - -o $(T) -lpthread >/dev/null 2>&1 && ./$(T) 2>/dev/null || echo -DUDF_NO_TLS; rm -f $(T))
endif

# glibc before 2.4 on i386 (Debian 4) compiles for the threads of Linux 2.4 unless told
ifneq ($(wildcard /usr/include/nptl/pthread.h),)
CFLAGS += -I/usr/include/nptl
NPTL := -L/usr/lib/nptl -Wl,--allow-shlib-undefined
endif

# Linker flags
LDFLAGS := $(NPTL) $(shell $(PKG_CONFIG) --libs $(FUSE_PKG) 2>/dev/null) -lpthread -lrt      # (clock_gettime is in librt before glibc 2.17)

# Linux 2.0 (COOP_THREADS=1): the cooperative threads of the MS-DOS build, not
# LinuxThreads, which loses its wake-up signals on that kernel
PTHREAD := -pthread
ifdef COOP_THREADS
CFLAGS += -DUDF_COOP_THREADS -I$(INC_DIR)/coop -include $(INC_DIR)/coop/pthread.h   # (first: a struct with a mutex is the same everywhere)
LDFLAGS := $(filter-out -lpthread,$(LDFLAGS))
PTHREAD :=
endif

# Extra flags from a packager (Debian: dpkg-buildflags, hardening)
CFLAGS += $(EXTRA_CFLAGS)
LDFLAGS += $(EXTRA_LDFLAGS)

# Debug vs Release (make 3.80, of Debian 3.1, knows no "else ifdef")
ifdef DEBUG
    CFLAGS += -g -O0 -DDEBUG -fsanitize=address -fsanitize=undefined
    LDFLAGS += -fsanitize=address -fsanitize=undefined
else
ifdef RELEASE
    CFLAGS += -O3 -march=native -DNDEBUG
else
ifdef PACKAGE
    # packages run on other machines: no -march=native
    CFLAGS += -O2 -g -DNDEBUG
else
    # Default: debug
    CFLAGS += -g -O0 -DDEBUG
endif
endif
endif

# Verbose output
ifneq ($(VERBOSE)$(V),)
    Q :=
    ECHO := @true
else
    Q := @
    ECHO := @echo
endif

# ============================================================================
# Source Files
# ============================================================================

# New core (docs/WRITE_ENGINE.md): volume layer, space management, formatter,
# block cache, device layer. The tools (mkudf26, udf-inspect) use only this.
CORE_SRCS := $(wildcard $(SRC_DIR)/core/*.c) $(SRC_DIR)/io/dev.c $(SRC_DIR)/io/bcache.c $(SRC_DIR)/io/mmc.c $(wildcard $(SRC_DIR)/crypt/*.c)
ifdef COOP_THREADS
CORE_SRCS += $(SRC_DIR)/dos/thread.c
endif
CORE_OBJS := $(patsubst $(SRC_DIR)/%.c,$(OBJ_DIR)/%.o,$(CORE_SRCS))

# File system layer on top of the core (src/fs/) and the FUSE front end
FS_SRCS := $(wildcard $(SRC_DIR)/fs/*.c)
FS_OBJS := $(patsubst $(SRC_DIR)/%.c,$(OBJ_DIR)/%.o,$(FS_SRCS))
UDF26FS := $(BIN_DIR)/udf26fs

# Tools sources
TOOL_SRCS := $(wildcard $(TOOL_DIR)/*.c)
TOOL_BINS := $(patsubst $(TOOL_DIR)/%.c,$(BIN_DIR)/tools/%,$(TOOL_SRCS))

# The names udf26-tools answers to (symlinks udf26-NAME)
UDF26_TOOLS_CMDS := ls cat cp add find mkdir rm rmdir mv df info

# Test sources
TEST_SRCS := $(wildcard $(TEST_DIR)/unit/*.c) $(wildcard $(TEST_DIR)/integration/*.c)
TEST_BINS := $(patsubst $(TEST_DIR)/%.c,$(BUILD_DIR)/tests/%,$(TEST_SRCS))

# ============================================================================
# Main Targets
# ============================================================================

.PHONY: all clean distclean install uninstall test tools help

# Default target: the driver (udf26fs) and the tools (mkudf26, udf-inspect)
# udf26fs takes libfuse 2.5 at least; without it (Debian 3.1), the tools, and
# the kernel module for what udf26fs does
ifeq ($(shell $(PKG_CONFIG) --atleast-version=3.2 fuse3 2>/dev/null && echo y || { $(PKG_CONFIG) --atleast-version=2.5 fuse 2>/dev/null && echo y; }),y)
all: $(UDF26FS) tools
else
all: tools
endif

# The FUSE driver
$(UDF26FS): $(OBJ_DIR)/fuse/udf26fs.o $(OBJ_DIR)/fuse/mon.o $(FS_OBJS) $(CORE_OBJS)
	$(ECHO) "  LD      $@"
	$(Q)mkdir -p $(@D)
	$(Q)$(LD) $^ $(LDFLAGS) -o $@

# ============================================================================
# Compilation Rules
# ============================================================================

# Key derivation (Argon2id over 1 GiB) is 4x slower unoptimized: always -O2
$(OBJ_DIR)/crypt/%.o: CFLAGS += -O2

# Compile source files (each rule makes its directory: make 3.79 has no order-only prerequisites)
$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	$(ECHO) "  CC      $<"
	$(Q)mkdir -p $(@D)
	$(Q)$(CC) $(CFLAGS) -c $< -o $@

# ============================================================================
# Tools
# ============================================================================

tools: $(TOOL_BINS)

# fsck.udf26 repairs through the file system layer too
$(BIN_DIR)/tools/fsck.udf26: $(TOOL_DIR)/fsck.udf26.c $(FS_OBJS) $(CORE_OBJS)
	$(ECHO) "  LD      $@"
	$(Q)mkdir -p $(OBJ_DIR)/tools $(@D)
	$(Q)$(CC) $(CFLAGS) -MF $(OBJ_DIR)/tools/fsck.udf26.d -MT $@ $< $(FS_OBJS) $(CORE_OBJS) $(NPTL) $(PTHREAD) $(EXTRA_LDFLAGS) -lrt -o $@

# udf26-tools (ls, cp, add... by the name it is called with) works through the file system layer too
$(BIN_DIR)/tools/udf26-tools: $(TOOL_DIR)/udf26-tools.c $(FS_OBJS) $(CORE_OBJS)
	$(ECHO) "  LD      $@"
	$(Q)mkdir -p $(OBJ_DIR)/tools $(@D)
	$(Q)$(CC) $(CFLAGS) -MF $(OBJ_DIR)/tools/udf26-tools.d -MT $@ $< $(FS_OBJS) $(CORE_OBJS) $(NPTL) $(PTHREAD) $(EXTRA_LDFLAGS) -lrt -o $@

# mkudf26 (formatter) and udf-inspect (volume dump) link only the new core
$(BIN_DIR)/tools/%: $(TOOL_DIR)/%.c $(CORE_OBJS)
	$(ECHO) "  LD      $@"
	$(Q)mkdir -p $(OBJ_DIR)/tools $(@D)
	$(Q)$(CC) $(CFLAGS) -MF $(OBJ_DIR)/tools/$*.d -MT $@ $< $(CORE_OBJS) $(NPTL) $(PTHREAD) $(EXTRA_LDFLAGS) -lrt -o $@

# ============================================================================
# Tests
# ============================================================================

# ----------------------------------------------------------------------------
# Automated test batteries (every run leaves a timestamped log in tests/results/)
#
#   make test-unit   engine unit tests on the host (plain, ASan+UBSan, TSan);
#                    image files only, nothing is mounted
#   make check       build + test-unit
# ----------------------------------------------------------------------------
.PHONY: test test-unit check

test: test-unit

test-unit:
	$(Q)tests/run-unit.sh

check: all test-unit

# ============================================================================
# Code Quality
# ============================================================================

.PHONY: lint format format-check

lint:
	$(ECHO) "Running static analysis..."
	$(Q)cppcheck --enable=all --suppress=missingIncludeSystem \
		-I$(INC_DIR) $(SRC_DIR)/

format:
	$(ECHO) "Formatting code..."
	$(Q)clang-format -i $(SRC_DIR)/**/*.c $(INC_DIR)/**/*.h

format-check:
	$(ECHO) "Checking code formatting..."
	$(Q)clang-format --dry-run -Werror $(SRC_DIR)/**/*.c $(INC_DIR)/**/*.h

# ============================================================================
# Installation
# ============================================================================

install: all
	$(ECHO) "Installing to $(PREFIX)..."
	$(Q)$(INSTALL) -d $(BINDIR)
	$(Q)[ ! -x $(UDF26FS) ] || $(INSTALL) -m 755 $(UDF26FS) $(BINDIR)/       # (not without libfuse)
	$(Q)for tool in $(TOOL_BINS); do \
		$(INSTALL) -m 755 $$tool $(BINDIR)/$$(basename $$tool); \
	done
	$(Q)$(INSTALL) -m 755 tools/udf26-test $(BINDIR)/udf26-test
	$(Q)# mount(8) looks for its helpers in /sbin: mount -t udf26 asks for the passphrase
	$(Q)$(INSTALL) -d $(DESTDIR)/sbin
	$(Q)ln -sf $(BINDIR)/udf26-unlock $(DESTDIR)/sbin/mount.udf26
	$(Q)# mkfs -t udf26 runs mkfs.udf26
	$(Q)ln -sf $(BINDIR)/mkudf26 $(DESTDIR)/sbin/mkfs.udf26
	$(Q)# fsck(8) runs fsck.udf26
	$(Q)ln -sf $(BINDIR)/fsck.udf26 $(DESTDIR)/sbin/fsck.udf26
	$(Q)# udf26-tools acts by the name it is called with
	$(Q)for c in $(UDF26_TOOLS_CMDS); do ln -sf udf26-tools $(BINDIR)/udf26-$$c; done
	$(Q)$(INSTALL) -d $(PREFIX)/share/man/man8
	$(Q)$(INSTALL) -m 644 man/*.8 $(PREFIX)/share/man/man8/
	$(Q)$(INSTALL) -d $(DOCDIR)
	$(Q)$(INSTALL) -m 644 README.md $(DOCDIR)/
	$(Q)$(INSTALL) -m 644 docs/*.md $(DOCDIR)/
	$(ECHO) "Installation complete!"

uninstall:
	$(ECHO) "Uninstalling from $(PREFIX)..."
	$(Q)rm -f $(BINDIR)/udf26fs $(BINDIR)/udf26-test
	$(Q)for tool in $(TOOL_BINS); do \
		rm -f $(BINDIR)/$$(basename $$tool); \
	done
	$(Q)rm -f $(DESTDIR)/sbin/mount.udf26 $(DESTDIR)/sbin/mkfs.udf26 $(DESTDIR)/sbin/fsck.udf26
	$(Q)for c in $(UDF26_TOOLS_CMDS); do rm -f $(BINDIR)/udf26-$$c; done
	$(Q)rm -f $(PREFIX)/share/man/man8/mkudf26.8 $(PREFIX)/share/man/man8/udf26fs.8 $(PREFIX)/share/man/man8/udf26-unlock.8 \
		$(PREFIX)/share/man/man8/udf26top.8 $(PREFIX)/share/man/man8/fsck.udf26.8
	$(Q)rm -rf $(DOCDIR)
	$(ECHO) "Uninstallation complete!"

# ============================================================================
# Cleanup
# ============================================================================

clean:
	$(ECHO) "Cleaning build artifacts..."
	$(Q)rm -rf $(BUILD_DIR)
	$(ECHO) "Clean complete!"

distclean: clean
	$(ECHO) "Removing all generated files..."
	$(Q)rm -rf $(DOC_DIR)/html $(DOC_DIR)/latex
	$(Q)find . -name "*.o" -delete
	$(Q)find . -name "*~" -delete
	$(ECHO) "Distclean complete!"

# ============================================================================
# Directory Creation
# ============================================================================

$(BUILD_DIR) $(OBJ_DIR) $(BIN_DIR) $(LIB_DIR):
	$(Q)mkdir -p $@

$(BIN_DIR)/tools:
	$(Q)mkdir -p $@

$(BUILD_DIR)/tests:
	$(Q)mkdir -p $@

# ============================================================================
# Help
# ============================================================================

help:
	@echo "udf2.6-tools - Build System"
	@echo "==========================="
	@echo ""
	@echo "Targets:"
	@echo "  all              - Build udf26fs and the tools (default; prefer ./build.sh)"
	@echo "  tools            - Build utility tools"
	@echo "  test             - Build and run tests"
	@echo "  lint             - Run static analysis"
	@echo "  format           - Format code with clang-format"
	@echo "  format-check     - Check code formatting"
	@echo "  install          - Install system-wide (requires sudo)"
	@echo "  uninstall        - Uninstall from system"
	@echo "  clean            - Remove build artifacts"
	@echo "  distclean        - Remove all generated files"
	@echo "  help             - Show this help message"
	@echo ""
	@echo "Build Configurations:"
	@echo "  make DEBUG=1     - Debug build with sanitizers"
	@echo "  make RELEASE=1   - Optimized release build"
	@echo "  make VERBOSE=1   - Show full compiler commands"
	@echo ""
	@echo "Installation:"
	@echo "  make PREFIX=/custom/path install"
	@echo ""
	@echo "Examples:"
	@echo "  make -j\$$(nproc)              - Parallel build"
	@echo "  make DEBUG=1 test          - Debug build and test"
	@echo "  make RELEASE=1 install     - Release build and install"

# ============================================================================
# Dependencies
# ============================================================================

# Every object records the headers it includes (-MMD -MP in CFLAGS), so a
# changed header rebuilds everything that uses it.
-include /dev/null $(shell find $(OBJ_DIR) -name '*.d' 2>/dev/null)      # (make 3.79 wants at least one)

# ============================================================================
# Phony Targets
# ============================================================================

.PHONY: all clean distclean install uninstall test tools help \
        lint format format-check

# ============================================================================
# Special Targets
# ============================================================================

# Don't delete intermediate files
.SECONDARY:

# Keep going on errors (for parallel builds)
.KEEP_GOING:
