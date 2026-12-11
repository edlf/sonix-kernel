#
# linux/arch/mips/boot/compressed/Makefile
#
# create a compressed zImage from the original vmlinux
#

ifdef CONFIG_KERNEL_ZSTD
# the kernel's preboot zstd (lib/decompress_unzstd.c) and its helpers
ZEXT		:= zst
OBJS 		:= $(obj)/head.o $(obj)/unzstd.o $(obj)/string.o $(obj)/ashldi3.o \
		   $(obj)/bswapsi.o $(obj)/bswapdi.o $(obj)/clz_ctz.o
CFLAGS_unzstd.o	:= -D__DISABLE_EXPORTS
else
ZEXT		:= gz
OBJS 		:= $(obj)/head.o $(obj)/misc.o
endif

targets		:= zImage vmlinuz vmlinux.bin.$(ZEXT) $(notdir $(OBJS)) piggy.o dummy.o

ifdef CONFIG_LOADADDR
LOADADDR=$(CONFIG_LOADADDR)
else
    LOADADDR=0x80010000
endif
ifneq ($(CONFIG_XIMAGE_LDADDR),0)
    XIMAGE_LOADADDR=$(CONFIG_XIMAGE_LDADDR)
else
    XIMAGE_LOADADDR=0x80F00000
endif


LD_ARGS 	:= -m elf32ltsmip -T $(src)/ld.script -Ttext $(XIMAGE_LOADADDR) -Bstatic -EL
OBJCOPY_ARGS 	:= -O elf32-tradlittlemips

ENTRY 		:= $(src)/entry
FILESIZE 	:= $(src)/filesize

KBUILD_CFLAGS := $(shell echo $(KBUILD_CFLAGS) | sed -e "s/-pg//")
KBUILD_CFLAGS := $(filter-out -fstack-protector -fno-stack-check -fstack-protector-strong, $(KBUILD_CFLAGS))
KBUILD_CFLAGS := $(KBUILD_CFLAGS) -D__KERNEL__ \
       -DBOOT_HEAP_SIZE=$(BOOT_HEAP_SIZE) -D"VMLINUX_LOAD_ADDRESS_ULL=$(VMLINUX_LOAD_ADDRESS)ull"

drop-sections	= .reginfo .mdebug .comment .note .pdr .options .MIPS.options
strip-flags	= $(addprefix --remove-section=,$(drop-sections))


$(obj)/vmlinux.bin.gz: vmlinux
	rm -f $(obj)/vmlinux.bin.gz
	$(OBJCOPY) -O binary $(strip-flags) vmlinux $(obj)/vmlinux.bin
	gzip -v9f $(obj)/vmlinux.bin

# -22 --ultra like arch/mips/boot/compressed (no size at the end: no appended DTB)
$(obj)/vmlinux.bin.zst: vmlinux
	rm -f $(obj)/vmlinux.bin.zst
	$(OBJCOPY) -O binary $(strip-flags) vmlinux $(obj)/vmlinux.bin
	$(ZSTD) -22 --ultra -q -c $(obj)/vmlinux.bin > $(obj)/vmlinux.bin.zst
	rm -f $(obj)/vmlinux.bin

$(obj)/head.o: $(obj)/head.S $(obj)/vmlinux.bin.$(ZEXT) vmlinux
	echo $(CC)
	$(CC) $(KBUILD_AFLAGS) $(a_flags) \
	-DIMAGESIZE=$(shell sh $(FILESIZE) $(obj)/vmlinux.bin.$(ZEXT)) \
	-DKERNEL_ENTRY=$(shell sh $(ENTRY) $(NM) vmlinux ) \
	-DLOADADDR=$(LOADADDR) \
	-I./include \
	-c -o $(obj)/head.o $<

$(obj)/vmlinuz: $(OBJS) $(src)/ld.script $(obj)/vmlinux.bin.$(ZEXT) $(obj)/dummy.o
	$(OBJCOPY) \
		--add-section=.image=$(obj)/vmlinux.bin.$(ZEXT) \
		--set-section-flags=.image=contents,alloc,load,readonly,data \
		$(obj)/dummy.o $(obj)/piggy.o
	$(LD) $(LD_ARGS) -o $@ $(OBJS) $(obj)/piggy.o
	$(OBJCOPY) $(OBJCOPY_ARGS) $@ $@ -R .comment -R .stab -R .stabstr -R .initrd -R .sysmap

zImage: $(obj)/vmlinuz
	$(OBJCOPY) -O binary $(obj)/vmlinuz $(obj)/zImage
	@rm -f $(obj)/vmlinuz

vmlinux.bin: $(VMLINUX)
	$(OBJCOPY) -O binary $(strip-flags) $(VMLINUX) $(obj)/vmlinux.bin

uImage: $(VMLINUX) vmlinux.bin
	rm -f $(obj)/vmlinux.bin.gz
	gzip -9 $(obj)/vmlinux.bin
	mkimage -A mips -O linux -T kernel -C gzip \
		-a $(LOADADDR) -e $(shell sh $(src)/tools/entry $(NM) $(VMLINUX) ) \
		-n 'Linux-$(KERNELRELEASE)' \
		-d $(obj)/vmlinux.bin.gz $(obj)/uImage
xImage: zImage
	mkimage -A mips -O linux -T kernel -C none \
		-a $(XIMAGE_LOADADDR) -e $(XIMAGE_LOADADDR) \
		-n 'Linux-$(KERNELRELEASE)' \
		-d $(obj)/zImage $(obj)/xImage
	@rm -f $(obj)/zImage
