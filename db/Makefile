#

TOPDIR = ..
include $(TOPDIR)/include/builddefs

LTCOMMAND = xfsrecover

# R1.3 — Minimum closure for xfsrecover.
#
# Original db/ inherited 49 db/<topic>.c modules (interactive xfs_db
# command implementations).  Empirical nm-of-objects analysis after
# R1.2 confirmed our objects (init.o + recover_*.o) reference exactly
# 0 symbols defined in any non-recover db/<topic>.c file (the only
# previous reference, type_set_tab_crc/spcrc, was removed in R1.3 as
# it only mutated the typtab cursor that interactive commands read).
#
# CFILES is therefore reduced to: init.c + 13 recover_*.c modules.
# Run `make` after each edit; if a link error appears, the closure
# was wrong and a topic must be added back.
#
# See docs/db-min-deps.md for the full closure analysis.
HFILES = init.h recover.h
CFILES = init.c \
	recover_scan.c recover_inode.c recover_bmbt.c recover_correlate.c \
	recover_dir.c recover_rmap.c recover_journal.c recover_carve.c \
	recover_attr.c recover_refcount.c recover_repair.c \
	recover_physscan.c recover_segscan.c
LSRCFILES = xfs_admin.sh xfs_ncheck.sh xfs_metadump.sh

LLDLIBS	= $(LIBXFS) $(LIBXLOG) $(LIBFROG) $(LIBUUID) $(LIBRT) $(LIBPTHREAD)
LTDEPENDENCIES = $(LIBXFS) $(LIBXLOG) $(LIBFROG)
LLDFLAGS += -static-libtool-libs

ifeq ($(ENABLE_READLINE),yes)
LLDLIBS += $(LIBREADLINE) $(LIBTERMCAP)
CFLAGS += -DENABLE_READLINE
endif

ifeq ($(ENABLE_EDITLINE),yes)
LLDLIBS += $(LIBEDITLINE) $(LIBTERMCAP)
CFLAGS += -DENABLE_EDITLINE
endif

default: depend $(LTCOMMAND)

include $(BUILDRULES)

install: default
	$(INSTALL) -m 755 -d $(PKG_SBIN_DIR)
	$(LTINSTALL) -m 755 $(LTCOMMAND) $(PKG_SBIN_DIR)
	$(INSTALL) -m 755 xfs_admin.sh $(PKG_SBIN_DIR)/xfs_admin
	$(INSTALL) -m 755 xfs_ncheck.sh $(PKG_SBIN_DIR)/xfs_ncheck
	$(INSTALL) -m 755 xfs_metadump.sh $(PKG_SBIN_DIR)/xfs_metadump
install-dev:

-include .dep
