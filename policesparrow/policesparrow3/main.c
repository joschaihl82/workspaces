#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <glib.h> 
#include <gtk/gtk.h>
#include <libxfce4panel/libxfce4panel.h>

// Explizit deklarieren, um den Fehler der impliziten Deklaration zu beheben.
// Der Compiler findet diese Signatur anscheinend nicht korrekt in libxfce4panel.h.
void xfce_panel_plugin_set_data(XfcePanelPlugin *plugin, gpointer data, GDestroyNotify notify);

// --- KONSTANTEN ---
#define PLUGIN_NAME "xfce4-security-monitor-plugin"
#define AUDIT_INTERVAL_SECONDS 5
#define COMPACT_WIDTH 100

// --- EMBEDDED CSS (Eingebettet als C-String) ---
static const char *const CSS_STYLE = 
    "/* Hintergrund und Schriftfarbe des gesamten Widgets */\n"
    ".security-monitor-bg {\n"
    "    background-color: #0D1321;\n"
    "    color: #E0E7FF;\n"
    "    font-family: 'Inter', sans-serif;\n"
    "}\n\n"
    "/* Fortschrittsbalken-Farben basierend auf den Klassen, die im C-Code gesetzt werden */\n"
    "/* ROT: Niedrige Sicherheit / Hohe Last */\n"
    ".progress_low progress {\n"
    "    background-image: none;\n"
    "    background-color: #FF0000;\n"
    "}\n\n"
    "/* GELB: Mittlere Sicherheit / Last */\n"
    ".progress_medium progress {\n"
    "    background-image: none;\n"
    "    background-color: #FFC107;\n"
    "}\n\n"
    "/* BLAU/GRÜN: Hohe Sicherheit / Niedrige Last */\n"
    ".progress_high progress {\n"
    "    background-image: none;\n"
    "    background-color: #00FF00;\n"
    "}\n";


// --- GLOBALE STRUKTUR ---
typedef struct
{
    GtkWidget *plugin;         
    GtkWidget *vbox;           
    GtkWidget *time_label;     
    GtkWidget *status_label;   
    GtkWidget *cpu_bar;        
    GtkWidget *audit_bar;      
    
    int cpu_load_percent;
    int security_score;

} MonitorPlugin;


// --- HELPER FUNKTIONEN ---

static void load_css_styling(void)
{
    GtkCssProvider *provider = gtk_css_provider_new();
    GdkScreen *screen = gdk_screen_get_default();
    
    if (gtk_css_provider_load_from_data(provider, CSS_STYLE, -1, NULL))
    {
        gtk_style_context_add_provider_for_screen(screen,
                                                   GTK_STYLE_PROVIDER(provider),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    
    g_object_unref(provider);
}


static void update_progress_bar(GtkWidget *bar, int value)
{
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), (double)value / 100.0);

    GtkStyleContext *context = gtk_widget_get_style_context(bar);
    
    gtk_style_context_remove_class(context, "progress_low");
    gtk_style_context_remove_class(context, "progress_medium");
    gtk_style_context_remove_class(context, "progress_high");
    
    if (value < 20) {
        gtk_style_context_add_class(context, "progress_low"); 
    } else if (value < 50) {
        gtk_style_context_add_class(context, "progress_medium"); 
    } else {
        gtk_style_context_add_class(context, "progress_high"); 
    }
}


// --- TIMER HANDLER ---

static gboolean audit_timer_callback(gpointer data)
{
    MonitorPlugin *monitor = (MonitorPlugin *)data;
    time_t timer;
    struct tm *tm_info;
    char buffer[128];
    
    time(&timer);
    tm_info = localtime(&timer);
    strftime(buffer, 128, "%H:%M:%S", tm_info);
    gtk_label_set_text(GTK_LABEL(monitor->time_label), buffer);
    
    // Simulierte CPU-Last
    monitor->cpu_load_percent = (rand() % 71) + 10;
    
    if (monitor->cpu_load_percent % AUDIT_INTERVAL_SECONDS == 0) 
    {
        monitor->security_score = (rand() % 50) + 50; 
        gtk_label_set_text(GTK_LABEL(monitor->status_label), "AUDIT LÄUFT...");
    } else {
        monitor->security_score = (rand() % 50) + 50; 
        gtk_label_set_text(GTK_LABEL(monitor->status_label), "Watchdog OK");
    }
    
    update_progress_bar(monitor->cpu_bar, 100 - monitor->cpu_load_percent);
    update_progress_bar(monitor->audit_bar, monitor->security_score);

    return TRUE;
}


// --- XFCE PANEL PLUGIN ERSTELLUNG ---

static GtkWidget *create_compact_bar_element(const char *icon_text, const char *label_text, GtkWidget **bar_ptr)
{
    GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    GtkWidget *vbox_inner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    GtkWidget *icon_label = gtk_label_new(icon_text);
    GtkWidget *text_label = gtk_label_new(label_text);
    
    gtk_style_context_add_class(gtk_widget_get_style_context(icon_label), "icon-label");
    gtk_style_context_add_class(gtk_widget_get_style_context(text_label), "text-label");

    *bar_ptr = gtk_progress_bar_new();
    gtk_widget_set_size_request(*bar_ptr, 8, 50); 
    
    // Korrigierte vertikale Ausrichtung über die Eigenschaft
    g_object_set(*bar_ptr, "orientation", GTK_ORIENTATION_VERTICAL, NULL);

    gtk_box_pack_start(GTK_BOX(vbox_inner), icon_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vbox_inner), text_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(hbox), *bar_ptr, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(hbox), vbox_inner, FALSE, FALSE, 0);

    return hbox;
}


/**
 * @brief Die offizielle Einstiegsfunktion für das XFCE-Panel-Plugin.
 * * Diese Funktion ersetzt das Makro XFCE_PANEL_PLUGIN_REGISTER_EXTERNAL und muss
 * den Namen 'xfce_panel_plugin_init' tragen und G_MODULE_EXPORT verwenden, 
 * um vom Xfce-Panel-Loader gefunden zu werden.
 * * @param plugin Das XfcePanelPlugin-Objekt, das erstellt wird.
 * @return XfcePanelPlugin* Das Plugin-Objekt selbst.
 */
G_MODULE_EXPORT XfcePanelPlugin *xfce_panel_plugin_init(XfcePanelPlugin *plugin)
{
    MonitorPlugin *monitor = g_slice_new(MonitorPlugin);
    monitor->plugin = gtk_event_box_new();
    gtk_container_add(GTK_CONTAINER(plugin), monitor->plugin);

    monitor->vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_add(GTK_CONTAINER(monitor->plugin), monitor->vbox);
    
    load_css_styling(); 

    // --- 1. Digitale Uhr ---
    monitor->time_label = gtk_label_new("11:17:00");
    gtk_style_context_add_class(gtk_widget_get_style_context(monitor->time_label), "time-display");
    gtk_widget_set_size_request(monitor->time_label, COMPACT_WIDTH, -1);
    gtk_box_pack_start(GTK_BOX(monitor->vbox), monitor->time_label, FALSE, FALSE, 0);
    
    // --- 2. CPU Bar ---
    GtkWidget *cpu_element = create_compact_bar_element("\u2699", "CPU %", &monitor->cpu_bar);
    gtk_box_pack_start(GTK_BOX(monitor->vbox), cpu_element, FALSE, FALSE, 0);
    
    // --- 3. Audit Score Bar ---
    GtkWidget *audit_element = create_compact_bar_element("\u26BF", "AUDIT", &monitor->audit_bar);
    gtk_box_pack_start(GTK_BOX(monitor->vbox), audit_element, FALSE, FALSE, 0);

    // --- 4. Einfacher Status Text ---
    monitor->status_label = gtk_label_new("Init...");
    gtk_style_context_add_class(gtk_widget_get_style_context(monitor->status_label), "status-text");
    gtk_box_pack_start(GTK_BOX(monitor->vbox), monitor->status_label, FALSE, FALSE, 0);
    
    gtk_style_context_add_class(gtk_widget_get_style_context(monitor->vbox), "security-monitor-bg");
    
    // Speichert die Struktur in das Plugin-Objekt, das beim Entfernen freigegeben wird
    xfce_panel_plugin_set_data(plugin, monitor, g_free); 
    
    g_timeout_add(1000, audit_timer_callback, monitor);

    gtk_widget_show_all(GTK_WIDGET(plugin));
    
    // Muss das Plugin-Objekt zurückgeben
    return plugin;
}

// Der vorherige ENTRY POINT Makro-Aufruf wurde durch die Funktion xfce_panel_plugin_init ersetzt.
