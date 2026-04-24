# --- KONFIGURATION ---
# Das resultierende Plugin wird ein Shared Object (.so) sein.
TARGET = xfce4-security-monitor-plugin.so
SRC = main.c
# Name der Plugin-Quelle (wird nicht kompiliert, nur für Lesezwecke)
PLUGIN_NAME = $(shell pkg-config --variable=plugindir libxfce4panel-2.0)
# Lokales Installationsverzeichnis (~/.local/lib/xfce4/panel/plugins/)
LOCAL_INSTALL_DIR = $(HOME)/.local/lib/xfce4/panel/plugins
# Der Compiler
CC = gcc

# Abfrage der notwendigen Compiler- und Linker-Flags für GTK3 und Xfce Panel
CFLAGS = $(shell pkg-config --cflags gtk+-3.0 libxfce4panel-2.0)
LDFLAGS = $(shell pkg-config --libs gtk+-3.0 libxfce4panel-2.0)

# --- ZIELE ---

.PHONY: all clean install

# Standardziel: Kompilieren
all: $(TARGET)

# Ziel zum Erstellen des Shared Object
$(TARGET): $(SRC)
	$(CC) -shared $(CFLAGS) -o $@ $^ $(LDFLAGS) -fPIC

# Ziel zum Aufräumen
clean:
	rm -f $(TARGET)

# Ziel zur Installation im lokalen Xfce Plugin-Verzeichnis
# Achtung: Dieses Verzeichnis muss möglicherweise manuell erstellt werden, falls es nicht existiert.
install: all
	@mkdir -p $(LOCAL_INSTALL_DIR)
	@cp $(TARGET) $(LOCAL_INSTALL_DIR)
	@echo
	@echo "--------------------------------------------------------"
	@echo "Plugin erfolgreich installiert in:"
	@echo "$(LOCAL_INSTALL_DIR)/$(TARGET)"
	@echo "Starten Sie das Xfce-Panel neu oder melden Sie sich ab/an,"
	@echo "um das Plugin in der Liste 'Panel-Elemente hinzufügen' zu sehen."
	@echo "--------------------------------------------------------"
