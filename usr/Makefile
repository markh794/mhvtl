#
# This makefile needs to be invoked as follows:
#
#make <options>
#
# Here, options include:
#
# 	all 	to build all utilities
# 	clean	to clean up all intermediate files
#
#
# Makefile magic
# $@ is a variable that expands to the name of the file being built
# $< is a variable that expands to the name of the source file
# @ at the beginning of the first line tell make not to echo the commands as it run it.
#

CURDIR = "../"

include ../config.mk

IFLAGS = -I ../include -I ../include/utils -I ../include/common -I ../ccan

CFLAGS = -Wall -Wshadow -g -O2 -D_LARGEFILE64_SOURCE $(RPM_OPT_FLAGS) $(IFLAGS)
CFLAGS += -MMD -MP # create header dependencies dynamically (.d files)
CFLAGS += -std=gnu99
CFLAGS += -DMHVTL_VERSION=\"$(VERSION).$(EXTRAVERSION)\"
CFLAGS += -DMHVTL_GITDATE=\"$(GITDATE)\"
CFLAGS += -DMHVTL_GITHASH=\"$(GITHASH)\"
CFLAGS += -D_GNU_SOURCE
CFLAGS += -DMHVTL_DEBUG
CFLAGS += -DMHVTL_HOME_PATH=\"$(MHVTL_HOME_PATH)\"
CFLAGS += -DMHVTL_CONFIG_PATH=\"$(MHVTL_CONFIG_PATH)\"
CFLAGS += -DSYSTEMD_SERVICE_DIR=\"$(SYSTEMD_SERVICE_DIR)\"
# Record the private library directory as RUNPATH so the binaries find
# libvtlscsi.so there without it being on the public library search path. This
# is a link-time flag; it is harmlessly ignored while compiling. The shared
# object itself is linked with CLFLAGS and needs no RUNPATH.
# --enable-new-dtags emits DT_RUNPATH (searched after LD_LIBRARY_PATH, so the
# test harness can still override with the build tree) rather than the legacy
# DT_RPATH some toolchains default to.
CFLAGS += -Wl,--enable-new-dtags -Wl,-rpath,$(MHVTL_LIBDIR)

CLFLAGS = -shared ${RPM_OPT_FLAGS}

# libudev: used only by the raw-disk hot-plug monitor (bin/mhvtl-bay-monitor).
UDEV_CFLAGS := $(shell pkg-config --cflags libudev)
UDEV_LIBS := $(shell pkg-config --libs libudev)

# Enable LZODEBUG
#LZODEBUG = -DLZO_DEBUG
LZODEBUG =

# files that need to be generated
GENERATED_FILES = $(patsubst cmd/%.in,bin/%,$(wildcard cmd/*.in))

# Exclude the TCMU-only programs from the default build (built under ifdef TCMU)
BINARIES = $(patsubst cmd/%.c,bin/%,$(filter-out cmd/mhvtl_tcmu_handler.c cmd/mhvtl-fabrics.c,$(wildcard cmd/*.c))) bin/dump_tape
ifdef TCMU
BINARIES += bin/mhvtl_tcmu_handler
# Exports the TCMU backstores over LIO fabrics; useless without them
BINARIES += bin/mhvtl-fabrics
endif
LIBRARIES = libvtlscsi.so

# Daemons are started by the systemd units / udev, not invoked by users, so
# they install under $(MHVTL_LIBEXECDIR); the remaining CLIs stay in
# $(PREFIX)/bin.
DAEMON_BINARIES = bin/vtltape bin/vtllibrary bin/mhvtl-bay-monitor
ifdef TCMU
DAEMON_BINARIES += bin/mhvtl_tcmu_handler
endif
# The systemd generator is installed only into SYSTEMD_GENERATOR_DIR (below);
# it is invoked by systemd, not by users, so it is not a CLI either.
CLI_BINARIES = $(filter-out $(DAEMON_BINARIES) bin/mhvtl-device-conf-generator,$(BINARIES))

all: | bin
all: $(LIBRARIES) $(BINARIES) $(GENERATED_FILES) validate_crc

bin :
	install -d -m 755 $@
	
# ================== objects ==================

# ------------ VTL objects
VTL_SRC = $(wildcard ./*.c)
VTL_DEP = $(VTL_SRC:.c=.d)
-include $(VTL_DEP)
%.o: %.c
	$(CC) $(CFLAGS) -o $@ -c $<

mhvtl_log.o mode.o \
smc.o spc.o \
vtlcart.o vtlcart_raw.o raw_bay_conf.o raw_bay_ops.o vtllib.o \
transport.o transport_mhvtl.o \
transport_userland.o: \
	CFLAGS += -fpic

# mhvtl_io and the streaming codecs need the lz4/zstd headers (linked into
# vtltape and dump_tape, not libvtlscsi).
mhvtl_io.o mhvtl_compress.o: \
	CFLAGS += $(LZ4_CFLAGS) $(ZSTD_CFLAGS)

# AES-256-GCM drive encryption, also linked into vtltape and dump_tape only
mhvtl_crypto.o: CFLAGS += $(CRYPTO_CFLAGS)


# ------------ personality modules
PM_SRC = $(wildcard pm/*.c)
PM_DEP = $(PM_SRC:.c=.d)
-include $(PM_DEP)
pm/%.o: pm/%.c
	$(CC) $(CFLAGS) -o $@ -c $<


# ------------ cmds
CMD_SRC = $(wildcard cmd/*.c)
CMD_DEP = $(CMD_SRC:.c=.d)
-include $(CMD_DEP)
cmd/%.o: cmd/%.c
	$(CC) $(CFLAGS) -o $@ -c $<

cmd/tape_util.o: \
	CFLAGS += -fPIC

cmd/mhvtl-bay-monitor.o: \
	CFLAGS += $(UDEV_CFLAGS)


# ------------ utils
UTILS_SRC = $(wildcard utils/*.c)
UTILS_DEP = $(UTILS_SRC:.c=.d)
-include $(UTILS_DEP)
utils/%.o: utils/%.c
	$(CC) $(CFLAGS) -o $@ -c $< 

utils/minilzo.o: \
		CFLAGS += $(LZODEBUG)

utils/q.o utils/subprocess.o utils/mhvtl_update.o utils/crc32c.o: \
		CFLAGS += -fpic


# ================== libs ==================

# Transport backend objects
CFLAGS += -DMHVTL_USERLAND_BACKEND
TRANSPORT_OBJ = transport.o transport_mhvtl.o transport_userland.o

ifdef TCMU
# libtcmu headers: installed ones (libtcmu-devel) first, then a tcmu-runner
# source tree in TCMU_SRC, then the copy in include/libtcmu, since Debian,
# Ubuntu and Tumbleweed ship none and EL ships no libtcmu at all.
# -idirafter keeps all of them behind our own headers.
ifdef TCMU_SRC
TCMU_CPPFLAGS = -idirafter $(TCMU_SRC)
endif
TCMU_CPPFLAGS += -idirafter ../include/libtcmu
# Link libtcmu.so when present, else its runtime soname: Debian's
# libtcmu2 ships only libtcmu.so.2. A build that links libtcmu statically
# (the EL packages) sets TCMU_LIBS itself.
TCMU_LIBS = $(if $(filter /%,$(shell $(CC) -print-file-name=libtcmu.so)),-ltcmu,\
	$(if $(filter /%,$(shell $(CC) -print-file-name=libtcmu.so.2)),-l:libtcmu.so.2))

ifeq ($(filter clean distclean uninstall,$(MAKECMDGOALS)),)
ifeq ($(strip $(TCMU_LIBS)),)
$(error TCMU=1: libtcmu library not found. Install libtcmu (Debian: libtcmu2) or build it from tcmu-runner (see INSTALL, "TCMU backend"))
endif
endif

CFLAGS += -DMHVTL_TCMU_BACKEND
TRANSPORT_OBJ += transport_tcmu.o
transport_tcmu.o: CFLAGS += -fpic
endif

libvtlscsi.so: vtllib.o mhvtl_log.o mode.o \
		vtlcart.o vtlcart_raw.o raw_bay_conf.o raw_bay_ops.o \
	 	spc.o smc.o \
	 	utils/q.o \
	 	utils/subprocess.o \
		utils/mhvtl_update.o \
		utils/crc32c.o \
		$(TRANSPORT_OBJ)
	$(CC) $(CLFLAGS) -o $@ $^ -lpthread

# ================== Commands and scripts ==================

bin/validate_crc: utils/validate_crc.o utils/crc32c.o utils/reed-solomon.o
	@$(CC) $(CFLAGS) -o $@ $^

.PHONY: validate_crc
validate_crc: bin/validate_crc
	@./bin/validate_crc

bin/tapeexerciser: cmd/tapeexerciser.o
	$(CC) $(CFLAGS) -o $@ $^

DUMP_MESSAGEQ_OBJ = cmd/dump_messageQ.o
bin/dump_messageQ: $(DUMP_MESSAGEQ_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(DUMP_MESSAGEQ_OBJ) -L. -lvtlscsi

VTLCMD_OBJ = cmd/vtlcmd.o
bin/vtlcmd:	$(VTLCMD_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(VTLCMD_OBJ) -L. -lvtlscsi

bin/preload_tape: bin/dump_tape
	@rm -f $@
	ln -s $? $@

bin/tape_util:
	@true

DUMP_TAPE_OBJ = cmd/tape_util.o \
		mhvtl_io.o \
		mhvtl_compress.o \
		mhvtl_crypto.o \
		utils/minilzo.o \
		utils/crc32c.o \
		utils/reed-solomon.o \
		pm/default_ssc_pm.o
bin/dump_tape: $(DUMP_TAPE_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(DUMP_TAPE_OBJ) -L. -lz $(LZ4_LIBS) $(ZSTD_LIBS) $(CRYPTO_LIBS) -lvtlscsi
		
MKTAPE_OBJ = cmd/mktape.o
bin/mktape: $(MKTAPE_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(MKTAPE_OBJ) -L. -lvtlscsi

RAW_FORMAT_OBJ = cmd/mhvtl-raw-format.o
bin/mhvtl-raw-format: $(RAW_FORMAT_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(RAW_FORMAT_OBJ) -L. -lvtlscsi

RAW_PROVISION_OBJ = cmd/mhvtl-raw-provision.o
bin/mhvtl-raw-provision: $(RAW_PROVISION_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(RAW_PROVISION_OBJ) -L. -lvtlscsi

BAY_MONITOR_OBJ = cmd/mhvtl-bay-monitor.o
bin/mhvtl-bay-monitor: $(BAY_MONITOR_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(BAY_MONITOR_OBJ) -L. -lvtlscsi $(UDEV_LIBS)

EDIT_TAPE_OBJ = cmd/edit_tape.o
bin/edit_tape: $(EDIT_TAPE_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(EDIT_TAPE_OBJ) -L. -lvtlscsi

VTLLIBRARY_OBJ = cmd/vtllibrary.o \
		vtl_cart_type.o \
		pm/stklxx_pm.o \
		pm/hp_smc_pm.o \
		pm/overland_pm.o \
		pm/spectra_pm.o \
		pm/scalar_pm.o \
		pm/ibm_smc_pm.o \
		pm/default_smc_pm.o
bin/vtllibrary:	$(VTLLIBRARY_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(VTLLIBRARY_OBJ) -L. -lvtlscsi

VTLTAPE_OBJ = cmd/vtltape.o \
		mhvtl_io.o ssc.o \
		mhvtl_compress.o \
		mhvtl_crypto.o \
		utils/minilzo.o \
		utils/crc32c.o \
		utils/reed-solomon.o \
		pm/default_ssc_pm.o \
		pm/ult3580_pm.o \
		pm/hp_ultrium_pm.o \
		pm/stk9x40_pm.o \
		pm/quantum_dlt_pm.o \
		pm/ait_pm.o \
		pm/t10000_pm.o \
		pm/ibm_03592_pm.o
bin/vtltape: $(VTLTAPE_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(VTLTAPE_OBJ) libvtlscsi.so -lz $(LZ4_LIBS) $(ZSTD_LIBS) $(CRYPTO_LIBS)

MHVTL_DEVICE_CONF_GENERATOR_OBJ = cmd/mhvtl-device-conf-generator.o
bin/mhvtl-device-conf-generator: $(MHVTL_DEVICE_CONF_GENERATOR_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(MHVTL_DEVICE_CONF_GENERATOR_OBJ) -L. -lvtlscsi

ifdef TCMU
# Standalone: writes configfs directly, needs nothing from libvtlscsi
MHVTL_FABRICS_OBJ = cmd/mhvtl-fabrics.o fabrics_conf.o fabrics_cfs.o fabrics_nft.o
bin/mhvtl-fabrics: $(MHVTL_FABRICS_OBJ)
	$(CC) $(CFLAGS) -o $@ $(MHVTL_FABRICS_OBJ)

MHVTL_TCMU_HANDLER_OBJ = cmd/mhvtl_tcmu_handler.o tcmu_aptpl.o fabrics_conf.o
cmd/mhvtl_tcmu_handler.o: CFLAGS += $(TCMU_CPPFLAGS)
bin/mhvtl_tcmu_handler: $(MHVTL_TCMU_HANDLER_OBJ) libvtlscsi.so
	$(CC) $(CFLAGS) -o $@ $(MHVTL_TCMU_HANDLER_OBJ) -L. -lvtlscsi $(TCMU_LIBS) -lpthread
endif

bin/make_vtl_media: cmd/make_vtl_media.in
	sed -e s'/@CONF_PATH@/$(CONFIG_PATH)/' \
	    -e s'/@HOME_PATH@/$(HOME_PATH)/' $< > $@
	chmod 755 $@

# ========== command targets ==========

$(DESTDIR)$(PREFIX)/bin:
	install -d -m 755 $@
$(DESTDIR)$(MHVTL_LIBDIR):
	install -d -m 755 $@
$(DESTDIR)$(MHVTL_LIBEXECDIR):
	install -d -m 755 $@

$(DESTDIR)$(MHVTL_LIBDIR)/%.so: %.so | $(DESTDIR)$(MHVTL_LIBDIR)
	install -m 755 $< $@
$(DESTDIR)$(MHVTL_LIBEXECDIR)/%: bin/% | $(DESTDIR)$(MHVTL_LIBEXECDIR)
	install -m 755 $< $@
$(DESTDIR)$(PREFIX)/bin/%: bin/% | $(DESTDIR)$(PREFIX)/bin
	install -m 755 $< $@
$(DESTDIR)$(PREFIX)/bin/tape_util: bin/tape_util
	@true

.PHONY:install
install: all \
		 $(addprefix $(DESTDIR)$(PREFIX)/,$(CLI_BINARIES) $(GENERATED_FILES)) \
		 $(patsubst bin/%,$(DESTDIR)$(MHVTL_LIBEXECDIR)/%,$(DAEMON_BINARIES)) \
		 $(addprefix $(DESTDIR)$(MHVTL_LIBDIR)/,$(LIBRARIES))
	@rm -f $(DESTDIR)$(PREFIX)/bin/preload_tape
	ln $(DESTDIR)$(PREFIX)/bin/dump_tape $(DESTDIR)$(PREFIX)/bin/preload_tape
	[ -d $(DESTDIR)$(SYSTEMD_GENERATOR_DIR) ] || install -d -m 755 $(DESTDIR)$(SYSTEMD_GENERATOR_DIR)
	install -m 755 bin/mhvtl-device-conf-generator $(DESTDIR)$(SYSTEMD_GENERATOR_DIR)/
	$(call RESTORECON_TREE,$(SYSTEMD_GENERATOR_DIR))
	# Migration: drop any libvtlscsi.so an older install left in the public
	# libdir; it now lives under $(MHVTL_LIBDIR) and is found via RUNPATH.
	rm -f $(DESTDIR)$(LIBDIR)/libvtlscsi.so
ifeq ($(ROOTUID),YES)
	ldconfig
endif

.PHONY: uninstall
uninstall:
	rm -f $(addprefix $(DESTDIR)$(PREFIX)/,$(CLI_BINARIES) $(GENERATED_FILES)) \
		  $(patsubst bin/%,$(DESTDIR)$(MHVTL_LIBEXECDIR)/%,$(DAEMON_BINARIES)) \
		  $(DESTDIR)$(PREFIX)/bin/preload_tape \
		  $(addprefix $(DESTDIR)$(MHVTL_LIBDIR)/,$(LIBRARIES)) \
		  $(DESTDIR)$(SYSTEMD_GENERATOR_DIR)/mhvtl-device-conf-generator
	$(call RESTORECON_TREE,$(SYSTEMD_GENERATOR_DIR))
ifeq ($(ROOTUID),YES)
	ldconfig
endif	

.PHONY:tar
tar:
	make -C ../ tar

.PHONY:tags
tags:
	etags -R *.[ch] ../kernel/*.h

# ========== Cleaning ==========

.PHONY:clean
clean:
	$(RM) *.d *.o *.so \
		pm/*.d pm/*.o \
		utils/*.d utils/*.o \
		cmd/*.d cmd/*.o \
		bin/*
	$(RM) TAGS

.PHONY:distclean
distclean: clean
