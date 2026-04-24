// Wir müssen den Q_OBJECT Makro manuell hinzufügen, da wir ihn nicht in der Header-Datei haben.
// Da dies eine Single-File-Lösung ist, muss dies in der Klassendefinition in der cpp-Datei stehen.
// Der Qt-Moc-Compiler wird dies bei der Kompilierung verarbeiten.
#include <QApplication>
#include <QWidget>
#include <QLabel>
#include <QGridLayout>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QTextEdit>
#include <QTimer>
#include <QProgressBar>
#include <QDateTime>
#include <QDebug>
#include <QRandomGenerator>
#include <QFrame>

// --- KONFIGURATION UND TYPDEFINITIONEN ---

// Die Audit-Verzögerung in Millisekunden (simuliert die 5-Sekunden-Ticks)
constexpr int AUDIT_INTERVAL_MS = 5000; 
constexpr char PRIMARY_BLUE[] = "#38BDF8"; // Cyber-Blue Akzent
constexpr char BACKGROUND_DARK[] = "#0D1321"; // Nahezu Schwarz
constexpr char CARD_BG[] = "#1C2A3A"; // Dunkelgrau für Karten

// Farben für Status
constexpr char COLOR_GREEN[] = "#00FF00";
constexpr char COLOR_RED[] = "#FF0000";
constexpr char COLOR_YELLOW[] = "#FFC107";
constexpr char COLOR_NEUTRAL_TEXT[] = "#E0E7FF"; // Helles Weiß für neutrale Werte

/**
 * Struktur zur Speicherung des aktuellen Systemstatus.
 * (Daten, die aus Systemaufrufen gesammelt würden)
 */
struct SystemStatus {
    int lynis_warnings = 0;
    int integrity_issues = 0;
    int cpu_load_percent = 0;
    int open_connections = 0;
    bool apparmor_active = true;
    bool ufw_active = true;
    bool kernel_hardened = true;
};

// --- Watchdog Dashboard Widget ---

class WatchdogDashboard : public QWidget {
    Q_OBJECT

public:
    WatchdogDashboard(QWidget *parent = nullptr) : QWidget(parent) {
        // Initialisiere den Status und den Zufallsgenerator
        status = SystemStatus{};
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, &WatchdogDashboard::runAuditCycle);

        setupUI();
        applyStyles();
        
        // Starte den Zyklus sofort
        timer->start(1000); // Ticken jede Sekunde für Countdown und kontinuierliche Checks
        auditCountdown = AUDIT_INTERVAL_MS / 1000;
        log_message("Systemgrundhärtung abgeschlossen. Starte autonomen Audit-Zyklus (alle 5s simuliert).", COLOR_GREEN);
    }

private slots:
    // Hauptfunktion des C++-Watchdogs
    void runAuditCycle() {
        // 1. Countdown-Logik und kontinuierliche Checks (läuft jede Sekunde)
        auditCountdown--;
        countdownLabel->setText(QStringLiteral("%1s").arg(auditCountdown));
        
        // Kontinuierliche Überwachung (Watchdogs, Performance)
        runWatchdogChecks();

        // 2. Voller Audit-Zyklus (läuft nur, wenn Countdown 0 erreicht)
        if (auditCountdown <= 0) {
            
            // Setze den Status auf "Läuft..."
            countdownLabel->setText("Läuft...");
            // Nutze die definierten Konstanten für Farben
            monitoringDot->setStyleSheet(QString("QLabel { background-color: %1; border-radius: 7px; border: 2px solid %1; }").arg(COLOR_YELLOW));
            monitoringDot->setMinimumWidth(18); // Größer während des Audits

            // Führe den simulierten Audit aus (Blockiert die GUI kurz, simuliert echte CPU-Last)
            runFullAudit(); 

            // Setze den Status zurück
            auditCountdown = AUDIT_INTERVAL_MS / 1000;
            monitoringDot->setStyleSheet(QString("QLabel { background-color: %1; border-radius: 7px; }").arg(COLOR_GREEN)); // Grün
            monitoringDot->setMinimumWidth(14); // Standardgröße

            lastAuditTimeLabel->setText("Letzter Zyklus: " + QDateTime::currentDateTime().toString("HH:mm:ss"));
        }
    }

private:
    SystemStatus status;
    QTimer *timer;
    int auditCountdown;

    // UI-Elemente
    QLabel *monitoringDot;
    QLabel *countdownLabel;
    QLabel *lastAuditTimeLabel;
    QTextEdit *logOutput;
    
    // Status-Karten-Elemente
    QLabel *apparmorState;
    QLabel *ufwState;
    QLabel *cpuLoadSpan;
    QProgressBar *loadBar;
    QLabel *kernelStatusSpan;
    QLabel *openConnectionsSpan;
    QLabel *warningsSpan;
    QLabel *issuesSpan;

    // Card-Widgets für Style-Anpassung
    QFrame *apparmorCard;
    QFrame *ufwCard;
    QFrame *loadCard;
    QFrame *kernelCard;
    QFrame *netCard;
    QFrame *auditSummaryCard;


    // --- Logik-Funktionen (Übernommen aus policesparrow.cpp) ---

    void log_message(const QString& message, const QString& color) {
        QString timeStamp = QDateTime::currentDateTime().toString("HH:mm:ss");
        // Log-Schriftgröße: 10pt (Entspricht ca. 13px)
        QString formattedMsg = QString("<span style=\"color:#5B6B80; font-size: 10pt;\">[%1] </span><span style=\"color:%2; font-size: 10pt;\">%3</span><br>")
                                       .arg(timeStamp)
                                       .arg(color)
                                       .arg(message);
        logOutput->insertHtml(formattedMsg);
        logOutput->ensureCursorVisible();
    }

    void updateCardStyle(QFrame* card, const QString& newBorderColor) {
        // Nutze CARD_BG Konstante
        card->setStyleSheet(QString("QFrame { background-color: %1; border-radius: 6px; border-left: 5px solid %2; border-top: 1px solid #334455; }").arg(CARD_BG).arg(newBorderColor));
    }

    void updateLabelStyle(QLabel* label, const QString& text, const QString& color) {
        // SCHRIFTGRÖSSE: Hauptwerte auf 12pt (ca. 16px) - maximaler Wert, um Lesbarkeit zu erhalten
        label->setText(text);
        label->setStyleSheet(QString("font-size: 12pt; font-weight: bold; color: %1;").arg(color));
    }
    
    // Hilfsfunktion für Card-Updates, um die Konsistenz zu gewährleisten
    void updateCardValueDisplay(QFrame* card, QLabel* stateLabel, const QString& valueText, const QString& color) {
        updateCardStyle(card, color);
        updateLabelStyle(stateLabel, valueText, COLOR_NEUTRAL_TEXT); // Status-Labels immer in neutraler Farbe, nur Border und Icon-Farbe ändern
        // Icon-Farbe ändern, falls ein Icon vorhanden ist (durch das 3. Label im vLayout)
        if (card->layout()->itemAt(1)->layout()->itemAt(2) != nullptr) {
            QLabel* iconLabel = qobject_cast<QLabel*>(card->layout()->itemAt(1)->layout()->itemAt(2)->widget());
            if (iconLabel) {
                // ICON GRÖSSE: 10pt (ca. 13px)
                iconLabel->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(color));
            }
        }
    }


    // Führt die kontinuierlichen Checks durch (jede Sekunde)
    void runWatchdogChecks() {
        // --- 1. Watchdog AppArmor ---
        if (QRandomGenerator::global()->bounded(100) > 95) { // 5% Fehler
            status.apparmor_active = false;
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 AppArmor inaktiv – Starte automatischen Neustart..."), COLOR_RED);
            updateCardValueDisplay(apparmorCard, apparmorState, "INAKTIV", COLOR_RED);
            status.apparmor_active = true;
        } else {
            updateCardValueDisplay(apparmorCard, apparmorState, "AKTIV", COLOR_GREEN);
        }

        // --- 2. Watchdog UFW ---
        if (QRandomGenerator::global()->bounded(100) > 98) { // 2% Fehler
            status.ufw_active = false;
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 UFW inaktiv – Setze Firewall-Regeln neu..."), COLOR_RED);
            updateCardValueDisplay(ufwCard, ufwState, "INAKTIV", COLOR_RED);
            status.ufw_active = true;
        } else {
            updateCardValueDisplay(ufwCard, ufwState, "AKTIV", COLOR_GREEN);
        }

        // --- 3. System-Last ---
        status.cpu_load_percent = QRandomGenerator::global()->bounded(71) + 10; // 10% bis 80%
        QString loadColor = COLOR_GREEN;
        if (status.cpu_load_percent > 70) {
            loadColor = COLOR_RED;
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 Hohe CPU-Last erkannt: %1%").arg(status.cpu_load_percent), COLOR_RED);
        } else if (status.cpu_load_percent > 50) {
            loadColor = COLOR_YELLOW;
        }
        
        cpuLoadSpan->setText(QString("%1%").arg(status.cpu_load_percent));
        loadBar->setValue(status.cpu_load_percent);
        // Progress Bar Style auf Basis der Lastfarbe setzen
        loadBar->setStyleSheet(QString("QProgressBar { background-color: #334455; border-radius: 4px; } QProgressBar::chunk { background-color: %1; border-radius: 4px; }").arg(loadColor));
        updateCardStyle(loadCard, loadColor);
        // Icon-Farbe manuell setzen, da es ein Custom-Layout ist
        QLabel* loadIcon = qobject_cast<QLabel*>(loadCard->layout()->itemAt(1)->layout()->itemAt(2)->widget());
        if(loadIcon) loadIcon->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(loadColor)); // ICON GRÖSSE: 10pt


        // --- 4. Kernel Härtung ---
        if (QRandomGenerator::global()->bounded(10) == 0) { // 10% Fehler
            status.kernel_hardened = false;
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 Kernel Härtung fehlgeschlagen – Führe Heilung durch..."), COLOR_RED);
            updateCardValueDisplay(kernelCard, kernelStatusSpan, "FEHLGESCHLAGEN", COLOR_RED);
            // Simulierte Heilung
            status.kernel_hardened = true;
            // Ersetze HTML-Code durch Unicode '✓'
            log_message(QStringLiteral("\u2713 Kernel-Parameter erneut gesetzt."), COLOR_GREEN);
        } else {
            updateCardValueDisplay(kernelCard, kernelStatusSpan, "GESICHERT", COLOR_GREEN);
        }

        // --- 5. Offene Netzwerkverbindungen ---
        status.open_connections = QRandomGenerator::global()->bounded(15);
        QString netColor = PRIMARY_BLUE;
        if (status.open_connections >= 10) {
            netColor = COLOR_RED;
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 Hohe Anzahl (%1) offener Verbindungen erkannt.").arg(status.open_connections), COLOR_RED);
        } else if (status.open_connections >= 6) {
            netColor = COLOR_YELLOW;
        }
        openConnectionsSpan->setText(QString("%1 AKTIV").arg(status.open_connections));
        // Verwende updateCardValueDisplay, um Icon-Farbe zu setzen
        updateCardValueDisplay(netCard, openConnectionsSpan, QString("%1 AKTIV").arg(status.open_connections), netColor);

        // Spezielles Update, da updateCardValueDisplay die Label-Farbe überschreibt, die hier eigentlich neutral sein soll.
        // Das Icon-Update ist in updateCardValueDisplay enthalten.
        updateLabelStyle(openConnectionsSpan, QString("%1 AKTIV").arg(status.open_connections), COLOR_NEUTRAL_TEXT);

    }
    
    // Führt den vollständigen, blockierenden Audit-Zyklus durch (alle 5 Sekunden)
    void runFullAudit() {
        // Ersetze HTML-Code durch Unicode '🔎'
        log_message(QStringLiteral("\U0001F50E Starte Lynis Audit & Paketintegritätsprüfung..."), COLOR_YELLOW);

        // Simuliere Lynis Audit
        status.lynis_warnings = QRandomGenerator::global()->bounded(8);
        if (status.lynis_warnings > 0) {
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 Sicherheitswarnungen erkannt (%1 gefunden)").arg(status.lynis_warnings), COLOR_RED);
        } else {
            // Ersetze HTML-Code durch Unicode '✓'
            log_message(QStringLiteral("\u2713 Lynis Audit abgeschlossen - Keine kritischen Warnungen gefunden."), COLOR_GREEN);
        }

        // Simuliere Integritätsprüfung
        status.integrity_issues = QRandomGenerator::global()->bounded(3);
        if (status.integrity_issues > 0) {
            // Ersetze HTML-Code durch Unicode '⚠️'
            log_message(QStringLiteral("\u26A0 Integritätsprobleme erkannt (%1 FAILED/missing)").arg(status.integrity_issues), COLOR_RED);
        } else {
            // Ersetze HTML-Code durch Unicode '✓'
            log_message(QStringLiteral("\u2713 Paketintegrität OK."), COLOR_GREEN);
        }

        // 6. Audit-Zusammenfassung aktualisieren
        warningsSpan->setText(QString("%1 Lynis Warnungen").arg(status.lynis_warnings));
        issuesSpan->setText(QString("%1 Integritätsprobleme").arg(status.integrity_issues));

        QString summaryColor = PRIMARY_BLUE;
        if (status.lynis_warnings > 0 || status.integrity_issues > 0) {
            summaryColor = COLOR_RED;
        }

        updateCardStyle(auditSummaryCard, summaryColor);
        // SCHRIFTGRÖSSE: Warnungen auf 12pt (fett)
        warningsSpan->setStyleSheet(QString("font-size: 12pt; font-weight: bold; color: %1;").arg(summaryColor));
        // SCHRIFTGRÖSSE: Probleme auf 10pt (normal)
        issuesSpan->setStyleSheet(QString("font-size: 10pt; font-weight: medium; color: %1;").arg(summaryColor));
        
        // Icon-Farbe des Audit Summary Card Icons aktualisieren
        QLabel* warningsIcon = qobject_cast<QLabel*>(auditSummaryCard->layout()->itemAt(1)->layout()->itemAt(2)->widget());
        if(warningsIcon) warningsIcon->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(summaryColor)); // ICON GRÖSSE: 10pt


        log_message("--- ZYKLUSABSCHLUSS ---", PRIMARY_BLUE);
    }

    // --- UI Setup ---

    QFrame* createStatusCard(const QString& title, QLabel*& valueLabel, const QString& subtitle, const QString& iconHtml, const QString& initialColor) {
        QFrame *card = new QFrame();
        card->setObjectName("StatusCard");
        updateCardStyle(card, initialColor);

        QVBoxLayout *vLayout = new QVBoxLayout(card);
        vLayout->setContentsMargins(15, 15, 15, 15);
        vLayout->setSpacing(5);

        QLabel *titleLabel = new QLabel(title);
        // SCHRIFTGRÖSSE: Titel auf 10pt (fett)
        titleLabel->setStyleSheet(QString("color: %1; font-size: 10pt; font-weight: bold; text-transform: uppercase; letter-spacing: 1px;").arg(PRIMARY_BLUE));
        vLayout->addWidget(titleLabel);

        QHBoxLayout *hLayout = new QHBoxLayout();
        hLayout->setSpacing(10);
        
        valueLabel = new QLabel();
        // Setze initial auf neutralen Text
        updateLabelStyle(valueLabel, "INIT", COLOR_NEUTRAL_TEXT); 
        hLayout->addWidget(valueLabel);
        hLayout->addStretch();
        
        QLabel *iconLabel = new QLabel(iconHtml);
        // ICON GRÖSSE: 10pt
        iconLabel->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(initialColor)); 
        hLayout->addWidget(iconLabel);

        vLayout->addLayout(hLayout);
        
        QLabel *subtitleLabel = new QLabel(subtitle);
        // SCHRIFTGRÖSSE: Untertitel auf 10pt (normal)
        subtitleLabel->setStyleSheet("color: #7B8A9E; font-size: 10pt; margin-top: 5px;");
        vLayout->addWidget(subtitleLabel);

        return card;
    }

    void setupUI() {
        // Haupt-Layout
        QVBoxLayout *mainLayout = new QVBoxLayout(this);
        mainLayout->setContentsMargins(20, 20, 20, 20);
        mainLayout->setSpacing(20);

        // Header (Titel hinzugefügt)
        QLabel *header = new QLabel("Policesparrow :: Panelmonitors");
        // SCHRIFTGRÖSSE: Haupttitel auf 14pt (fett, ersetzt 18pt)
        header->setStyleSheet(QString("font-size: 14pt; font-weight: 800; color: %1; letter-spacing: 2px;").arg(PRIMARY_BLUE));
        header->setAlignment(Qt::AlignCenter);
        mainLayout->addWidget(header);

        QLabel *subHeader = new QLabel("AUTONOMOUS SYSTEM HARDENING AND AUDIT PROTOCOL | STATUS: ONLINE");
        // SCHRIFTGRÖSSE: Untertitel auf 10pt (normal)
        subHeader->setStyleSheet("font-size: 10pt; color: #5B6B80; margin-bottom: 10px;");
        subHeader->setAlignment(Qt::AlignCenter);
        mainLayout->addWidget(subHeader);

        // Monitoring Status Panel
        QFrame *statusPanel = new QFrame();
        statusPanel->setStyleSheet(QString("QFrame { background-color: %1; border-radius: 6px; border: 2px solid %2; }").arg(CARD_BG).arg(PRIMARY_BLUE));
        QHBoxLayout *statusLayout = new QHBoxLayout(statusPanel);
        statusLayout->setContentsMargins(15, 15, 15, 15);
        statusLayout->setSpacing(15); // Abstand hinzufügen

        monitoringDot = new QLabel();
        monitoringDot->setFixedSize(14, 14);
        monitoringDot->setStyleSheet(QString("QLabel { background-color: %1; border-radius: 7px; }").arg(COLOR_GREEN));
        
        // Titel und Info nebeneinander im Status Panel
        QVBoxLayout *titleLayout = new QVBoxLayout();
        titleLayout->setSpacing(0);
        titleLayout->setContentsMargins(0, 0, 0, 0);

        QHBoxLayout *dotTitleLayout = new QHBoxLayout();
        dotTitleLayout->setSpacing(10);
        dotTitleLayout->addWidget(monitoringDot, 0, Qt::AlignVCenter);
        
        QLabel *title = new QLabel("OPERATION STATUS");
        // SCHRIFTGRÖSSE: Status-Titel auf 12pt (fett)
        title->setStyleSheet(QString("font-size: 12pt; font-weight: bold; color: %1;").arg(PRIMARY_BLUE));
        dotTitleLayout->addWidget(title, 0, Qt::AlignVCenter);
        dotTitleLayout->addStretch(1);
        titleLayout->addLayout(dotTitleLayout);
        
        QHBoxLayout *countdownLayout = new QHBoxLayout();
        QLabel *nextAudit = new QLabel("Nächster Audit-Zyklus startet in:");
        // SCHRIFTGRÖSSE: Countdown-Text auf 10pt (normal)
        nextAudit->setStyleSheet("color: #BCCCDD; font-size: 10pt;");
        countdownLayout->addWidget(nextAudit);
        
        countdownLabel = new QLabel("5s");
        // SCHRIFTGRÖSSE: Countdown-Wert auf 10pt (fett)
        countdownLabel->setStyleSheet(QString("font-weight: bold; color: %1; font-size: 10pt;").arg(PRIMARY_BLUE));
        countdownLayout->addWidget(countdownLabel);
        countdownLayout->addStretch();
        
        titleLayout->addLayout(countdownLayout);
        
        statusLayout->addLayout(titleLayout);
        statusLayout->addStretch();

        lastAuditTimeLabel = new QLabel("Letzter Zyklus: -");
        // SCHRIFTGRÖSSE: Letzter Zyklus auf 10pt (normal)
        lastAuditTimeLabel->setStyleSheet("color: #7B8A9E; font-size: 10pt;");
        statusLayout->addWidget(lastAuditTimeLabel, 0, Qt::AlignVCenter);
        mainLayout->addWidget(statusPanel);
        
        // Monitoring Grid (3x2)
        QGridLayout *grid = new QGridLayout();
        grid->setSpacing(15);

        // 1. AppArmor Status Card (Icon: \u26D8 Schild)
        apparmorCard = createStatusCard("AppArmor Policy Enforcement", apparmorState, 
                                        "Applikations-Profile überwacht und ggf. neu gestartet.", QStringLiteral("\u26D8"), COLOR_GREEN);
        grid->addWidget(apparmorCard, 0, 0);

        // 2. UFW Firewall Status Card (Icon: \u26A1 Blitz)
        ufwCard = createStatusCard("UFW Network Firewall", ufwState, 
                                   "Netzwerk-Zugriffskontrolle, Standard: Deny.", QStringLiteral("\u26A1"), COLOR_GREEN);
        grid->addWidget(ufwCard, 0, 1);

        // 3. System-Last & Performance Card (CUSTOM LAYOUT FÜR PROGRESS BAR)
        loadCard = new QFrame();
        updateCardStyle(loadCard, COLOR_GREEN);
        QVBoxLayout *loadVLayout = new QVBoxLayout(loadCard);
        loadVLayout->setContentsMargins(15, 15, 15, 15);
        loadVLayout->setSpacing(5);
        
        QLabel *loadTitle = new QLabel("System-Last (CPU)");
        // SCHRIFTGRÖSSE: Titel auf 10pt (fett)
        loadTitle->setStyleSheet(QString("color: %1; font-size: 10pt; font-weight: bold; text-transform: uppercase; letter-spacing: 1px;").arg(PRIMARY_BLUE));
        loadVLayout->addWidget(loadTitle);
        
        QHBoxLayout *loadHLayout = new QHBoxLayout();
        cpuLoadSpan = new QLabel("15%");
        updateLabelStyle(cpuLoadSpan, "15%", COLOR_NEUTRAL_TEXT);
        loadHLayout->addWidget(cpuLoadSpan);
        loadHLayout->addStretch();
        
        QLabel *loadIcon = new QLabel(QStringLiteral("\u2699")); // Icon: \u2699 Zahnrad
        // ICON GRÖSSE: 10pt
        loadIcon->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(COLOR_GREEN));
        loadHLayout->addWidget(loadIcon);
        loadVLayout->addLayout(loadHLayout);
        
        // Progress Bar Styling
        loadBar = new QProgressBar();
        loadBar->setRange(0, 100);
        loadBar->setTextVisible(false);
        loadBar->setFixedHeight(5);
        // Style mit definierter Farbe
        loadBar->setStyleSheet(QString("QProgressBar { background-color: #334455; border: none; border-radius: 2px; } QProgressBar::chunk { background-color: %1; border-radius: 2px; }").arg(COLOR_GREEN));
        loadVLayout->addWidget(loadBar);
        
        QLabel *loadSubtitle = new QLabel("Durchschnittliche CPU-Auslastung.");
        // SCHRIFTGRÖSSE: Untertitel auf 10pt (normal)
        loadSubtitle->setStyleSheet("color: #7B8A9E; font-size: 10pt; margin-top: 5px;");
        loadVLayout->addWidget(loadSubtitle);

        grid->addWidget(loadCard, 0, 2);

        // 4. Kernel Härtung (Sysctl) Card (Icon: \u269B Atom)
        kernelCard = createStatusCard("Kernel Hardening (Sysctl)", kernelStatusSpan, 
                                      "Kritische Kernel-Parameter auf Härtung geprüft.", QStringLiteral("\u269B"), COLOR_GREEN);
        grid->addWidget(kernelCard, 1, 0);

        // 5. Offene Netzwerkverbindungen Card (Icon: \u261E Hand)
        netCard = createStatusCard("Offene Netzwerkverbindungen", openConnectionsSpan, 
                                   "Überwachung auf unbefugte Prozesse/Ports.", QStringLiteral("\u261E"), PRIMARY_BLUE);
        updateLabelStyle(openConnectionsSpan, "3 AKTIV", COLOR_NEUTRAL_TEXT);
        grid->addWidget(netCard, 1, 1);
        
        // 6. Audit-Zusammenfassung Card (Wird im Audit-Zyklus gefüllt)
        auditSummaryCard = new QFrame();
        updateCardStyle(auditSummaryCard, PRIMARY_BLUE);
        QVBoxLayout *auditVLayout = new QVBoxLayout(auditSummaryCard);
        auditVLayout->setContentsMargins(15, 15, 15, 15);
        
        QLabel *auditTitle = new QLabel("LETZTE AUDIT-ERGEBNISSE");
        // SCHRIFTGRÖSSE: Titel auf 10pt (fett)
        auditTitle->setStyleSheet(QString("color: %1; font-size: 10pt; font-weight: bold; text-transform: uppercase; letter-spacing: 1px;").arg(PRIMARY_BLUE));
        auditVLayout->addWidget(auditTitle);

        QHBoxLayout *warningsHLayout = new QHBoxLayout();
        warningsSpan = new QLabel("0 Lynis Warnungen");
        // SCHRIFTGRÖSSE: Warnungen auf 12pt (fett)
        warningsSpan->setStyleSheet(QString("font-size: 12pt; font-weight: bold; color: %1;").arg(PRIMARY_BLUE));
        warningsHLayout->addWidget(warningsSpan);
        warningsHLayout->addStretch();
        QLabel *warningsIcon = new QLabel(QStringLiteral("\u26BF")); // Icon: \u26BF Gewicht
        // ICON GRÖSSE: 10pt
        warningsIcon->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(PRIMARY_BLUE));
        warningsHLayout->addWidget(warningsIcon);
        auditVLayout->addLayout(warningsHLayout);
        
        issuesSpan = new QLabel("0 Integritätsprobleme");
        // SCHRIFTGRÖSSE: Probleme auf 10pt (normal)
        issuesSpan->setStyleSheet(QString("font-size: 10pt; font-weight: medium; color: %1;").arg(PRIMARY_BLUE));
        auditVLayout->addWidget(issuesSpan);
        
        QLabel *auditSubtitle = new QLabel("Zuletzt geprüft: Paket-Integrität und Härtung.");
        // SCHRIFTGRÖSSE: Untertitel auf 10pt (normal)
        auditSubtitle->setStyleSheet("color: #7B8A9E; font-size: 10pt; margin-top: 5px;");
        auditVLayout->addWidget(auditSubtitle);

        grid->addWidget(auditSummaryCard, 1, 2);

        mainLayout->addLayout(grid);

        // Log Console
        QLabel *logHeader = new QLabel("SYSTEM PROTOKOLL :: DEBUG CONSOLE");
        // SCHRIFTGRÖSSE: Log-Titel auf 12pt (fett)
        logHeader->setStyleSheet(QString("font-size: 12pt; font-weight: bold; color: %1; margin-top: 10px;").arg(PRIMARY_BLUE));
        mainLayout->addWidget(logHeader);

        logOutput = new QTextEdit();
        logOutput->setReadOnly(true);
        // SCHRIFTGRÖSSE: Log-Ausgabe auf 10pt (ca. 13px)
        logOutput->setStyleSheet("background-color: #05080E; color: #E0E7FF; border: 1px solid #334455; font-family: monospace; padding: 10px; font-size: 10pt;");
        logOutput->setFixedHeight(250);
        log_message("Starte Paranoid Systemhärtung...", "#BCCCDD");
        // Ersetze HTML-Code durch Unicode '⚙️'
        log_message(QStringLiteral("--- \u2699 Initialisierung der Härtungsdienste ---"), PRIMARY_BLUE);

        mainLayout->addWidget(logOutput);
    }

    void applyStyles() {
        // Globaler Style Sheet für das dunkle Agency-Theme
        // Basis-Schriftgröße für alle Widgets auf 10pt (ca. 13px)
        setStyleSheet(
            QString("QWidget { background-color: %1; color: #E0E7FF; font-family: 'Inter', 'Segoe UI', sans-serif; font-size: 10pt; }"
                    "QFrame#StatusCard { border: 1px solid #334455; }"
                    "QFrame { border: none; }")
            .arg(BACKGROUND_DARK)
        );
        this->setMinimumSize(900, 750);
    }
};

// --- Standard Qt main() Funktion ---
#include "main.moc"

int main(int argc, char *argv[]) {
    QApplication a(argc, argv);
    
    WatchdogDashboard w;
    w.setWindowTitle("CIA-Sparrow Operations Dashboard");
    w.show();

    return a.exec();
}
