# Makefile to build bootx64.efi from bootx64.asm and run it under QEMU+OVMF
# Assumes: nasm and qemu-system-x86_64 are installed and OVMF.fd is present in the project root.

NASM	  := nasm
QEMU	  := qemu-system-x86_64
OVMF	  := OVMF.fd

SRC	   := bootx64.asm
EFI_BIN   := bootx64.efi
EFI_IMG   := efi_img
EFI_BOOT  := $(EFI_IMG)/EFI/BOOT
EFI_TARGET := $(EFI_BOOT)/BOOTX64.EFI

NASM_FLAGS := -f bin

.PHONY: all prepare run clean

all: $(EFI_BIN)

$(EFI_BIN): $(SRC)
	@echo "Assembling $< -> $@"
	$(NASM) $(NASM_FLAGS) -o $@ $<

prepare: all
	@echo "Preparing FAT image directory $(EFI_BOOT)"
	@mkdir -p $(EFI_BOOT)
	@cp -f $(EFI_BIN) $(EFI_TARGET)
	@echo "Copied $(EFI_BIN) -> $(EFI_TARGET)"

run: prepare
	@if [ ! -f "$(OVMF)" ]; then \
	  echo "ERROR: OVMF firmware '$(OVMF)' not found in project root."; \
	  echo "Place your OVMF.fd file here or set OVMF variable in the Makefile."; \
	  exit 1; \
	fi
	@echo "Starting QEMU with OVMF and $(EFI_TARGET)"
	$(QEMU) -m 512M -net none \
	  -drive file=fat:rw:$(EFI_IMG),format=raw \
	  -bios $(OVMF)

clean:
	@echo "Cleaning build artifacts"
	@rm -f $(EFI_BIN)
	@rm -rf $(EFI_IMG)

