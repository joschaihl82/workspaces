# Toolchain Definition
CC      = x86_64-w64-mingw32-gcc
CFLAGS  = -Wall -Wextra -O3 -nostdlib \
          -fno-stack-protector -fpic \
          -fshort-wchar -mno-red-zone
LDFLAGS = -Wl,--subsystem,10 -e efi_main

# Dateinamen
TARGET  = bootx64.efi
SOURCE  = bootx64.c

# Standard-Ziel
all: $(TARGET)

$(TARGET): $(SOURCE)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

# Aufräumen
clean:
	rm -f $(TARGET)

# Hilfs-Target zum Erstellen eines Test-Ordners (EFI/BOOT/)
image: all
	mkdir -p iso/EFI/BOOT
	cp $(TARGET) iso/EFI/BOOT/BOOTX64.EFI
	@echo "EFI-Struktur in ./iso erstellt. Bereit für USB oder QEMU."

# Startet QEMU (falls installiert) mit dem erstellten Image
run: image
	qemu-system-x86_64 -bios bios64.bin -net none -drive file=fat:rw:iso,format=raw