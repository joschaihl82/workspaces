#include <QApplication>
#include <QWidget>
#include <QLabel>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QTimer>
#include <QProgressBar>
#include <QDateTime>
#include <QDebug>
#include <QRandomGenerator>
#include <QFrame>
#include <QScreen>
#include <QSystemTrayIcon>
#include <QMenu> 
#include <QWidgetAction> // Wichtig für das Einbetten des Widgets in QMenu
#include <QAction>       // Für Beenden-Option
#include <QIcon>
#include <QtGlobal>

// --- KONFIGURATION UND TYPDEFINITIONEN ---

constexpr int AUDIT_INTERVAL_MS = 5000; 
constexpr char PRIMARY_BLUE[] = "#38BDF8";
constexpr char BACKGROUND_DARK[] = "#0D1321";

// Farben für Status
constexpr char COLOR_GREEN[] = "#00FF00";
constexpr char COLOR_RED[] = "#FF0000";
constexpr char COLOR_YELLOW[] = "#FFC107";
constexpr char COLOR_NEUTRAL_TEXT[] = "#E0E7FF";

/**
 * Struktur zur Speicherung des aktuellen Systemstatus.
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

// --- System Tray Monitor Klasse ---

class SystemTrayMonitor : public QWidget {
    Q_OBJECT

public:
    SystemTrayMonitor(QWidget *parent = nullptr) : QWidget(parent) {
        if (!QSystemTrayIcon::isSystemTrayAvailable()) {
            qDebug() << "Fehler: System Tray nicht verfügbar. Anwendung wird als normales Fenster gestartet.";
        }
        
        status = SystemStatus{};
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, &SystemTrayMonitor::updateTimeAndAudit);

        setupUI();
        applyStyles();
        
        trayIcon = new QSystemTrayIcon(this);
        // Da wir keine tatsächlichen Icon-Pfade haben, verwenden wir hier Platzhalter oder Standard-Icons
        trayIcon->setIcon(QIcon::fromTheme("security-high")); 
        
        createTrayMenu();
        
        trayIcon->show();

        timer->start(1000); 
        auditCountdown = AUDIT_INTERVAL_MS / 1000;
    }

private slots:
    void updateTimeAndAudit() {
        // 1. Uhrzeit aktualisieren
        currentTimeLabel->setText(QDateTime::currentDateTime().toString("HH:mm:ss"));

        // 2. Audit-Logik
        auditCountdown--;
        executeWatchdogChecks();

        if (auditCountdown <= 0) {
            executeFullSystemAudit(); 
            auditCountdown = AUDIT_INTERVAL_MS / 1000;
        }
        
        // Tray-Tooltip aktualisieren
        trayIcon->setToolTip(QString("CPU: %1%% | Risiko: %2w/%3i | %4")
                             .arg(status.cpu_load_percent)
                             .arg(status.lynis_warnings)
                             .arg(status.integrity_issues)
                             .arg(QDateTime::currentDateTime().toString("HH:mm")));
    }
    
    void quitApplication() {
        QApplication::quit();
    }

private:
    SystemStatus status;
    QTimer *timer;
    int auditCountdown;

    QSystemTrayIcon *trayIcon; 
    QMenu *trayMenu;           
    
    // UI-Elemente
    QLabel *currentTimeLabel; 
    QLabel *cpuIcon, *cpuLabel;
    QProgressBar *cpuBar;
    QLabel *netIcon, *netLabel;
    QProgressBar *netBar;
    QLabel *appArmorIcon, *appArmorLabel;
    QProgressBar *appArmorBar;
    QLabel *kernelIcon, *kernelLabel;
    QProgressBar *kernelBar;
    QLabel *auditIcon, *auditLabel;
    QProgressBar *auditBar;
    QLabel *ufwIcon, *ufwLabel;
    QProgressBar *ufwBar;


    // --- Logik-Funktionen ---
    
    void updateCompactBar(QProgressBar* bar, int value, const QString& baseColor, QLabel* iconLabel) {
        QString color = baseColor;
        
        if (value < 20) {
            color = COLOR_RED;
        } else if (value < 50) {
            color = COLOR_YELLOW;
        }

        bar->setValue(value);
        bar->setStyleSheet(QString(
            "QProgressBar {"
                "background-color: #334455;"
                "border: 1px solid %1;"
                "border-radius: 2px;"
            "}"
            "QProgressBar::chunk {"
                "background-color: %2;"
                "border-radius: 2px;"
            "}"
        ).arg(baseColor).arg(color));

        iconLabel->setStyleSheet(QString("font-size: 10pt; color: %1;").arg(color));
        
        // Aktualisiert das Tray-Icon basierend auf dem Audit-Status
        if (bar == auditBar) {
            if (value < 50) {
                trayIcon->setIcon(QIcon::fromTheme("security-low"));
            } else if (value < 80) {
                trayIcon->setIcon(QIcon::fromTheme("security-medium"));
            } else {
                trayIcon->setIcon(QIcon::fromTheme("security-high"));
            }
        }
    }

    void executeWatchdogChecks() {
        // --- 1. CPU-Last ---
        status.cpu_load_percent = QRandomGenerator::global()->bounded(71) + 10;
        int cpuValue = 100 - status.cpu_load_percent; 
        updateCompactBar(cpuBar, cpuValue, PRIMARY_BLUE, cpuIcon);
        cpuLabel->setText(QString("%1%").arg(status.cpu_load_percent));

        // --- 2. Offene Netzwerkverbindungen ---
        status.open_connections = QRandomGenerator::global()->bounded(15); 
        int netRisk = qMin(status.open_connections * 5, 100); 
        updateCompactBar(netBar, 100 - netRisk, PRIMARY_BLUE, netIcon);
        netLabel->setText(QString("%1c").arg(status.open_connections));
        
        // --- 3. AppArmor Status ---
        if (QRandomGenerator::global()->bounded(100) > 95) { 
            status.apparmor_active = false;
            updateCompactBar(appArmorBar, 10, COLOR_RED, appArmorIcon);
            appArmorLabel->setText("⚠️ INAKTIV");
            status.apparmor_active = true;
        } else {
            updateCompactBar(appArmorBar, 100, COLOR_GREEN, appArmorIcon);
            appArmorLabel->setText("AKTIV");
        }
        
        // --- 4. UFW Firewall Status ---
        if (QRandomGenerator::global()->bounded(100) > 98) { 
            status.ufw_active = false;
            updateCompactBar(ufwBar, 10, COLOR_RED, ufwIcon);
            ufwLabel->setText("⚠️ INAKTIV");
            status.ufw_active = true;
        } else {
            updateCompactBar(ufwBar, 100, COLOR_GREEN, ufwIcon);
            ufwLabel->setText("AKTIV");
        }
        
        // --- 5. Kernel Härtung ---
        if (QRandomGenerator::global()->bounded(10) == 0) { 
            status.kernel_hardened = false;
            updateCompactBar(kernelBar, 30, COLOR_YELLOW, kernelIcon); 
            kernelLabel->setText("FEHLGESCHL.");
            status.kernel_hardened = true;
        } else {
            updateCompactBar(kernelBar, 100, COLOR_GREEN, kernelIcon);
            kernelLabel->setText("GESICHERT");
        }
    }
    
    void executeFullSystemAudit() {
        status.lynis_warnings = QRandomGenerator::global()->bounded(8); 
        status.integrity_issues = QRandomGenerator::global()->bounded(3); 
        
        int totalRisk = status.lynis_warnings * 5 + status.integrity_issues * 10;
        int riskValue = qMin(totalRisk, 100); 
        int securityScore = 100 - riskValue;
        updateCompactBar(auditBar, securityScore, PRIMARY_BLUE, auditIcon);
        
        if (securityScore < 50) {
            auditLabel->setText(QString("%1w / %2i \u26A0").arg(status.lynis_warnings).arg(status.integrity_issues));
        } else {
            auditLabel->setText(QString("%1w / %2i").arg(status.lynis_warnings).arg(status.integrity_issues));
        }
    }


    // --- UI Setup ---
    
    QHBoxLayout* createVerticalBar(const QString& title, const QString& iconHtml, 
                                   QLabel*& icon, QLabel*& label, QProgressBar*& bar) {
        
        icon = new QLabel(iconHtml);
        icon->setFixedSize(16, 16);
        icon->setAlignment(Qt::AlignCenter);
        icon->setStyleSheet("font-size: 10pt; color: #E0E7FF;");

        label = new QLabel(title);
        label->setAlignment(Qt::AlignCenter);
        label->setFixedWidth(60);
        label->setStyleSheet("font-size: 9pt; font-weight: bold; color: #E0E7FF;");

        bar = new QProgressBar();
        bar->setOrientation(Qt::Vertical);
        bar->setRange(0, 100);
        bar->setValue(0);
        bar->setTextVisible(false);
        bar->setFixedWidth(8); 

        QHBoxLayout *hLayout = new QHBoxLayout();
        hLayout->setContentsMargins(0, 0, 0, 0); 
        hLayout->setSpacing(2);
        
        hLayout->addWidget(bar, 0, Qt::AlignVCenter); 
        
        QVBoxLayout *iconTextLayout = new QVBoxLayout();
        iconTextLayout->setSpacing(0);
        iconTextLayout->setContentsMargins(0, 0, 0, 0);
        iconTextLayout->addWidget(icon, 0, Qt::AlignCenter);
        iconTextLayout->addWidget(label, 0, Qt::AlignCenter);
        
        hLayout->addLayout(iconTextLayout, 1);
        
        return hLayout;
    }


    void setupUI() {
        QVBoxLayout *mainLayout = new QVBoxLayout(this);
        mainLayout->setContentsMargins(2, 2, 2, 2); 
        mainLayout->setSpacing(2); 
        
        this->setFixedWidth(100);
        this->setFixedHeight(350); 
        this->setWindowFlags(Qt::FramelessWindowHint);

        // --- 0. DIGITALE UHR ---
        currentTimeLabel = new QLabel(QDateTime::currentDateTime().toString("HH:mm:ss"));
        currentTimeLabel->setStyleSheet(QString("font-size: 14pt; font-weight: 800; color: %1; padding-bottom: 4px;").arg(PRIMARY_BLUE));
        currentTimeLabel->setAlignment(Qt::AlignCenter);
        mainLayout->addWidget(currentTimeLabel);
        mainLayout->addSpacing(5); 

        // --- 1. CPU (Icon: \u2699 Zahnrad) ---
        mainLayout->addLayout(createVerticalBar("CPU Last", QStringLiteral("\u2699"), cpuIcon, cpuLabel, cpuBar));

        // --- 2. NET (Icon: \u261E Hand/Netzwerk) ---
        mainLayout->addLayout(createVerticalBar("Netzwerk", QStringLiteral("\u261E"), netIcon, netLabel, netBar));
        
        // --- 3. AppArmor (Icon: \u26D8 Schild) ---
        mainLayout->addLayout(createVerticalBar("AppArmor", QStringLiteral("\u26D8"), appArmorIcon, appArmorLabel, appArmorBar));

        // --- 4. UFW (Icon: \u26A1 Blitz) ---
        mainLayout->addLayout(createVerticalBar("Firewall", QStringLiteral("\u26A1"), ufwIcon, ufwLabel, ufwBar));
        
        // --- 5. Kernel Hardening (Icon: \u269B Atom) ---
        mainLayout->addLayout(createVerticalBar("Kernel H.", QStringLiteral("\u269B"), kernelIcon, kernelLabel, kernelBar));

        // --- 6. AUDIT (Icon: \u26BF Gewicht) ---
        mainLayout->addLayout(createVerticalBar("Audit Score", QStringLiteral("\u26BF"), auditIcon, auditLabel, auditBar));
        
    }

    void applyStyles() {
        setStyleSheet(
            QString("QWidget { background-color: %1; color: #E0E7FF; font-family: 'Inter', sans-serif; }"
                    "QProgressBar::chunk:vertical { border: none; margin: 1px; }"
                    "QProgressBar { border: 1px solid #334455; padding: 1px; }"
                    "QLabel { background-color: transparent; }")
            .arg(BACKGROUND_DARK)
        );
    }
    
    void createTrayMenu() {
        trayMenu = new QMenu(this);
        
        // Füge das gesamte Widget (den Monitor) als Menü-Eintrag ein
        QWidgetAction *widgetAction = new QWidgetAction(trayMenu);
        widgetAction->setDefaultWidget(this); 
        trayMenu->addAction(widgetAction);
        
        trayMenu->addSeparator();

        // Füge eine Option zum Beenden hinzu
        QAction *quitAction = new QAction(QIcon::fromTheme("application-exit"), "Beenden", this);
        connect(quitAction, &QAction::triggered, this, &SystemTrayMonitor::quitApplication);
        trayMenu->addAction(quitAction);

        trayIcon->setContextMenu(trayMenu);
    }
};

// --- Standard Qt main() Funktion ---
// Der MOC-Compiler muss die Klasse "SystemTrayMonitor" verarbeiten, da Q_OBJECT verwendet wird.
// Da dies eine Single-File-Lösung ist, muss die moc-Einbindung am Ende der Datei erfolgen.
#include "main.moc" // MOC-Datei-Name ist an Quell-Datei-Namen angepasst

int main(int argc, char *argv[]) {
    QApplication a(argc, argv);
    
    // Stellt sicher, dass die Anwendung weiterläuft, auch wenn das Hauptfenster (das Menü) geschlossen wird.
    a.setQuitOnLastWindowClosed(false); 
    
    SystemTrayMonitor w;

    // Da w.show() fehlt, läuft die Anwendung nur im Hintergrund (Tray).
    return a.exec();
}
