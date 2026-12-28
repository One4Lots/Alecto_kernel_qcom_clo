#
# arch/arm64/boot/Makefile
#
# This file is included by the global makefile so that you can add your own
# architecture-specific flags and dependencies.
#
# This file is subject to the terms and conditions of the GNU General Public
# License.  See the file "COPYING" in the main directory of this archive
# for more details.
#
# Copyright (C) 2012, ARM Ltd.
# Author: Will Deacon <will.deacon@arm.com>
#
# Based on the ia64 boot/Makefile.
#

OBJCOPYFLAGS_Image :=-O binary -R .note -R .note.gnu.build-id -R .comment -S

targets := Image Image.bz2 Image.gz Image.lz4 Image.lzma Image.lzo dtbo.img dtb.img

DTB_OBJS := $(shell if [ -d "$(obj)/dts" ]; then find "$(obj)/dts" -name '*.dtb'; fi)

DTBO_OBJS := $(shell if [ -d "$(obj)/dts" ]; then find "$(obj)/dts" -name '*.dtbo'; fi)


$(obj)/Image: vmlinux FORCE
	$(call if_changed,objcopy)

$(obj)/Image.bz2: $(obj)/Image FORCE
	$(call if_changed,bzip2)

$(obj)/Image.gz: $(obj)/Image FORCE
	$(call if_changed,gzip)

$(obj)/Image.lz4: $(obj)/Image FORCE
	$(call if_changed,lz4)

$(obj)/Image.lzma: $(obj)/Image FORCE
	$(call if_changed,lzma)

$(obj)/Image.lzo: $(obj)/Image FORCE
	$(call if_changed,lzo)

# Do not list the dtb/dtbo files as prerequisites here: this sub-make
# would re-validate them through the %.dtb/%.dtbo pattern rules, and
# since saved .cmd files are not loaded for them in this context
# (single-target builds clear $(targets) in scripts/Makefile.build),
# if_changed_dep would recompile every dtb/dtbo a second time. The
# arch-level dtbo.img/dtb.img targets depend on dtbs, so the files
# are already built when this runs; FORCE repacks every build.
quiet_cmd_mkdtboimg = DTBOIMG $@
      cmd_mkdtboimg = python3 $(srctree)/scripts/dtc/mkdtboimg.py create $@ --page_size=4096 $(DTBO_OBJS)

quiet_cmd_catdtb = CAT     $@
      cmd_catdtb = (cat $(DTB_OBJS) > $@) || (rm -f $@; false)

$(obj)/dtbo.img: FORCE
	$(call if_changed,mkdtboimg)

$(obj)/dtb.img: FORCE
	$(call if_changed,catdtb)

install:
	$(CONFIG_SHELL) $(srctree)/$(src)/install.sh $(KERNELRELEASE) \
	$(obj)/Image System.map "$(INSTALL_PATH)"

zinstall:
	$(CONFIG_SHELL) $(srctree)/$(src)/install.sh $(KERNELRELEASE) \
	$(obj)/Image.gz System.map "$(INSTALL_PATH)"
