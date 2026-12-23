KDIR := $(KDIR)
MDIR := $(realpath $(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
ODIR := $(MDIR)
KERNEL_RELEASE := $(shell cat $(KDIR)/include/config/kernel.release 2>/dev/null)
KERNEL_HAS_MO := $(shell echo "$(KERNEL_RELEASE)" | \
	awk -F. '{print ($$1 > 6 || ($$1 == 6 && $$2 >= 13))}')

# Linux 6.13 added MO= for a separate module output directory.
ifeq ($(KERNEL_HAS_MO),1)
KBUILD_ARGS := M=$(MDIR) MO=$(ODIR)
else
KBUILD_ARGS := M=$(MDIR)
endif

ifneq ($(KDIR),)
$(info -- KDIR: $(KDIR))
$(info -- MDIR: $(MDIR))
$(info -- OUTPUT DIR: $(ODIR))
$(info -- KERNEL RELEASE: $(KERNEL_RELEASE))
$(info -- KBUILD_ARGS: $(KBUILD_ARGS))
endif

.PHONY: all compdb clean format check-format

all: check_symbol
	$(MAKE) -C $(KDIR) $(KBUILD_ARGS) modules
	./check_symbol $(ODIR)/kernelsu.ko $(KDIR)/vmlinux
compdb:
	python3 $(MDIR)/.vscode/generate_compdb.py -O $(KDIR) $(MDIR)
clean:
	$(MAKE) -C $(KDIR) $(KBUILD_ARGS) clean
	rm -f check_symbol
check_symbol: tools/check_symbol.c
	$(CC) tools/check_symbol.c -o check_symbol
format:
	git -C $(MDIR) ls-files -z -- "*.c" "*.h" ":!:preinit/runner/nolibc/**" | xargs -0 clang-format -i
check-format:
	git -C $(MDIR) ls-files -z -- "*.c" "*.h" ":!:preinit/runner/nolibc/**" | xargs -0 clang-format --dry-run --Werror

# Keep a new line here!! Because someone may append config
