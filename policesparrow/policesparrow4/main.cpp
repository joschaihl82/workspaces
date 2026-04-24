#include <QApplication>
#include <QWidget>
#include <QTimer>
#include <QProgressBar>
#include <QLabel>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QDateTime>
#include <QRandomGenerator>
#include <QColor> // Für QColor
#include <QPalette> // Für QPalette

// --- MONITOR WIDGET DEFINITION (ersetzt MonitorWidget.h) ---

/**
 * @brief Implementiert die Funktionalität und das Layout des Security-Monitors.
 * * Diese Klasse emuliert die Logik des ursprünglichen Xfce-Plugins, indem sie 
 * einen Timer zur Aktualisierung der Uhrzeit und der simulierten CPU/Audit-Werte verwendet.
 */
class MonitorWidget : public QWidget
{
    Q_OBJECT

public:
    // Konstruktor
    explicit MonitorWidget(QWidget *parent = nullptr);
    // Destruktor
    ~MonitorWidget() override = default;

private slots:
    // Slot, der bei jedem Tick des Timers aufgerufen wird
    void updateMonitorData();

private:
    // UI-Elemente
    QLabel *timeLabel;
    QLabel *statusLabel;
    QProgressBar *cpuBar;
    QProgressBar *auditBar;
    QTimer *updateTimer;

    // Methoden zur Initialisierung
    void setupUI();
    // setupStyles wurde entfernt
    void updateProgressBar(QProgressBar *bar, int value, bool isCpu);
    QWidget *createCompactBarElement(const QString &iconText, QProgressBar **barPtr);
};


// --- MONITOR WIDGET IMPLEMENTIERUNG (ersetzt MonitorWidget.cpp) ---

// --- KONSTANTEN ---
static const int AUDIT_INTERVAL_SECONDS = 5;
static const int COMPACT_WIDTH = 120;
static const int BAR_HEIGHT = 50;

MonitorWidget::MonitorWidget(QWidget *parent)
    : QWidget(parent), timeLabel(nullptr), statusLabel(nullptr), cpuBar(nullptr), auditBar(nullptr)
{
    // Setzen Sie den ObjectName für Stylesheet-Referenz (jetzt nur für Debugging/Identifizierung)
    setObjectName("MonitorWidget");
    
    setupUI();
    // Der Aufruf von setupStyles() wurde entfernt
    
    updateTimer = new QTimer(this);
    connect(updateTimer, &QTimer::timeout, this, &MonitorWidget::updateMonitorData);
    updateTimer->start(1000); // 1-Sekunden-Timer
    
    // Erste Initialisierung
    updateMonitorData();
}

/**
 * @brief Erstellt ein kompaktes Element mit Icon, Label und vertikalem Fortschrittsbalken.
 */
QWidget *MonitorWidget::createCompactBarElement(const QString &iconText, QProgressBar **barPtr)
{
    QWidget *container = new QWidget;
    QHBoxLayout *hBox = new QHBoxLayout(container);
    hBox->setContentsMargins(0, 0, 0, 0);
    hBox->setSpacing(2);

    QVBoxLayout *vBoxInner = new QVBoxLayout();
    vBoxInner->setContentsMargins(0, 0, 0, 0);
    vBoxInner->setSpacing(0);

    // Icon (z.B. Unicode-Zeichen)
    QLabel *iconLabel = new QLabel(iconText);
    iconLabel->setAlignment(Qt::AlignCenter);
    
    // Fortschrittsbalken
    QProgressBar *bar = new QProgressBar();
    bar->setOrientation(Qt::Vertical);
    bar->setTextVisible(false); // Text im Balken ausblenden
    bar->setFixedWidth(8);
    bar->setFixedHeight(BAR_HEIGHT);
    
    *barPtr = bar; // Speichern der Referenz
    
    // Füllt den inneren Container (Icon und Text)
    vBoxInner->addWidget(iconLabel);
    vBoxInner->addStretch(); // Abstandshalter, um den Balken zu zentrieren

    hBox->addWidget(bar);
    hBox->addLayout(vBoxInner);

    return container;
}

/**
 * @brief Richtet das gesamte Layout des Widgets ein.
 */
void MonitorWidget::setupUI()
{
    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(5, 5, 5, 5);
    mainLayout->setSpacing(5);

    // 1. Digitale Uhr
    timeLabel = new QLabel("HH:MM:SS");
    timeLabel->setAlignment(Qt::AlignCenter);
    timeLabel->setObjectName("TimeDisplay");
    timeLabel->setFixedWidth(COMPACT_WIDTH);
    mainLayout->addWidget(timeLabel);

    // Container für die vertikalen Balken
    QHBoxLayout *barsLayout = new QHBoxLayout();
    barsLayout->setContentsMargins(0, 0, 0, 0);
    barsLayout->setSpacing(10);
    
    QWidget *cpuElement = createCompactBarElement("\u2699", &cpuBar); // CPU-Zahnrad
    QWidget *auditElement = createCompactBarElement("\u26BF", &auditBar); // Audit/Sicherheitsschild

    barsLayout->addWidget(cpuElement);
    barsLayout->addWidget(auditElement);
    barsLayout->addStretch(1); // Füllt den restlichen Platz

    mainLayout->addLayout(barsLayout);
    
    // 2. Status-Text
    statusLabel = new QLabel("Init...");
    statusLabel->setAlignment(Qt::AlignCenter);
    statusLabel->setObjectName("StatusText");
    mainLayout->addWidget(statusLabel);
}

/**
 * @brief Aktualisiert den Fortschrittsbalken und setzt die Farbe über QPalette (kein CSS).
 */
void MonitorWidget::updateProgressBar(QProgressBar *bar, int value, bool isCpu)
{
    bar->setValue(value);
    
    // Die Logik für die CPU-Last muss umgekehrt werden: Niedrige Last = hohe Punktzahl (grün)
    int score = isCpu ? (100 - value) : value;

    QColor chunkColor;
    if (score < 20) {
        chunkColor = QColor(255, 0, 0); // Rot
    } else if (score < 50) {
        chunkColor = QColor(255, 193, 7); // Gelb
    } else {
        chunkColor = QColor(0, 255, 0); // Grün
    }

    // Setzt die Farbe des Fortschritts-Chunks über die Palette.
    QPalette palette = bar->palette();
    palette.setColor(QPalette::Highlight, chunkColor); 
    bar->setPalette(palette);
}

/**
 * @brief Aktualisiert die Monitor-Daten (Zeit, CPU-Sim, Audit-Sim).
 */
void MonitorWidget::updateMonitorData()
{
    // Zeit aktualisieren
    QDateTime now = QDateTime::currentDateTime();
    timeLabel->setText(now.toString("hh:mm:ss"));
    
    // Simulierte CPU-Last (10% bis 80%)
    int cpuLoadPercent = QRandomGenerator::global()->bounded(10, 81);
    
    // Simulierte Audit-Sicherheit (50% bis 100%)
    int securityScore = QRandomGenerator::global()->bounded(50, 101);

    if (now.time().second() % AUDIT_INTERVAL_SECONDS == 0) 
    {
        // Alle 5 Sekunden einen "Audit"-Status anzeigen
        statusLabel->setText("AUDIT LÄUFT...");
    } else {
        statusLabel->setText("Watchdog OK");
    }
    
    // Update des CPU-Balkens (Wert 100-load, damit hohe Werte grün sind)
    updateProgressBar(cpuBar, cpuLoadPercent, true);
    
    // Update des Audit-Balkens
    updateProgressBar(auditBar, securityScore, false);
}

// --- MAIN ENTRY POINT (ersetzt main.cpp) ---

int main(int argc, char *argv[])
{
    // Erstellt das Qt-Anwendungsobjekt
    QApplication app(argc, argv);
    
    // Erstellt und zeigt das Monitor-Widget an
    MonitorWidget monitor;
    monitor.setWindowTitle("Qt6 Security Monitor (No CSS)");
    monitor.show();
    
    // Startet die Ereignisschleife der Anwendung
    return app.exec();
}
// Fügt den MOC-Header für die Klasse MonitorWidget hinzu. Dies ist bei einer einzigen Datei erforderlich.
#include "main.moc"
