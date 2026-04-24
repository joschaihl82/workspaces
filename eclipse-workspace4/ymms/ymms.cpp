// ymms.cpp
#include <QApplication>
#include <QWidget>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QPushButton>
#include <QSlider>
#include <QLabel>
#include <QListWidget>
#include <QFileDialog>
#include <QMediaPlayer>
#include <QMediaPlaylist>
#include <QMediaMetaData>
#include <QStyle>
#include <QFileInfo>
#include <QUrl>

static bool isMp3File(const QString &path) {
    return path.endsWith(".mp3", Qt::CaseInsensitive);
}

class XmmsClone : public QWidget {
    Q_OBJECT

public:
    XmmsClone(QWidget *parent = nullptr) : QWidget(parent) {
        setWindowTitle("xmms-clone (MP3 only)");
        resize(700, 360);

        player = new QMediaPlayer(this);
        playlist = new QMediaPlaylist(this);
        player->setPlaylist(playlist);

        // Top: track label
        labelTrack = new QLabel("No track", this);
        labelTrack->setMinimumHeight(24);

        // Playlist
        listWidget = new QListWidget(this);
        listWidget->setSelectionMode(QAbstractItemView::SingleSelection);

        // Buttons
        btnOpen = new QPushButton("Open", this);
        btnPrev = new QPushButton(style()->standardIcon(QStyle::SP_MediaSkipBackward), "Prev", this);
        btnPlay = new QPushButton(style()->standardIcon(QStyle::SP_MediaPlay), "Play", this);
        btnStop = new QPushButton(style()->standardIcon(QStyle::SP_MediaStop), "Stop", this);
        btnNext = new QPushButton(style()->standardIcon(QStyle::SP_MediaSkipForward), "Next", this);

        // Seek and volume
        seekSlider = new QSlider(Qt::Horizontal, this);
        seekSlider->setRange(0, 1000);
        seekSlider->setEnabled(false);

        volumeSlider = new QSlider(Qt::Horizontal, this);
        volumeSlider->setRange(0, 100);
        volumeSlider->setValue(100);
        player->setVolume(100);

        // Layout
        QVBoxLayout *mainV = new QVBoxLayout(this);
        mainV->addWidget(labelTrack);

        QHBoxLayout *midH = new QHBoxLayout();
        midH->addWidget(listWidget, 3);

        QVBoxLayout *controlsV = new QVBoxLayout();
        controlsV->addWidget(btnOpen);
        QHBoxLayout *btnRow = new QHBoxLayout();
        btnRow->addWidget(btnPrev);
        btnRow->addWidget(btnPlay);
        btnRow->addWidget(btnStop);
        btnRow->addWidget(btnNext);
        controlsV->addLayout(btnRow);
        controlsV->addStretch();
        midH->addLayout(controlsV, 1);

        mainV->addLayout(midH);
        mainV->addWidget(seekSlider);
        mainV->addWidget(new QLabel("Volume", this));
        mainV->addWidget(volumeSlider);

        // Connections
        connect(btnOpen, &QPushButton::clicked, this, &XmmsClone::openFiles);
        connect(btnPlay, &QPushButton::clicked, this, &XmmsClone::togglePlayPause);
        connect(btnStop, &QPushButton::clicked, player, &QMediaPlayer::stop);
        connect(btnNext, &QPushButton::clicked, playlist, &QMediaPlaylist::next);
        connect(btnPrev, &QPushButton::clicked, playlist, &QMediaPlaylist::previous);

        connect(listWidget, &QListWidget::itemDoubleClicked, this, &XmmsClone::playListItem);
        connect(playlist, &QMediaPlaylist::currentIndexChanged, this, &XmmsClone::onCurrentIndexChanged);

        connect(player, &QMediaPlayer::positionChanged, this, &XmmsClone::onPositionChanged);
        connect(player, &QMediaPlayer::durationChanged, this, &XmmsClone::onDurationChanged);
        connect(player, QOverload<QMediaPlayer::Error>::of(&QMediaPlayer::error), this, &XmmsClone::onError);

        connect(seekSlider, &QSlider::sliderPressed, this, [=](){ seeking = true; });
        connect(seekSlider, &QSlider::sliderReleased, this, [=](){
            seeking = false;
            qint64 dur = player->duration();
            if (dur > 0) {
                qint64 pos = qRound((seekSlider->value() / 1000.0) * dur);
                player->setPosition(pos);
            }
        });

        connect(volumeSlider, &QSlider::valueChanged, player, &QMediaPlayer::setVolume);

        // Initialize
        seeking = false;
    }

private slots:
    void openFiles() {
        QFileDialog dlg(this, "Open MP3 files");
        dlg.setFileMode(QFileDialog::ExistingFiles);
        dlg.setNameFilter("MP3 files (*.mp3)");
        if (dlg.exec()) {
            QStringList files = dlg.selectedFiles();
            for (const QString &f : files) {
                if (!isMp3File(f)) continue;
                playlist->addMedia(QUrl::fromLocalFile(f));
                QListWidgetItem *it = new QListWidgetItem(QFileInfo(f).fileName());
                it->setData(Qt::UserRole, f);
                listWidget->addItem(it);
            }
            if (playlist->mediaCount() > 0 && player->state() != QMediaPlayer::PlayingState) {
                playlist->setCurrentIndex(0);
                updateTrackLabel(0);
            }
            seekSlider->setEnabled(true);
        }
    }

    void togglePlayPause() {
        if (player->state() == QMediaPlayer::PlayingState) {
            player->pause();
            btnPlay->setText("Play");
            btnPlay->setIcon(style()->standardIcon(QStyle::SP_MediaPlay));
        } else {
            if (playlist->isEmpty()) return;
            player->play();
            btnPlay->setText("Pause");
            btnPlay->setIcon(style()->standardIcon(QStyle::SP_MediaPause));
        }
    }

    void playListItem(QListWidgetItem *item) {
        QString path = item->data(Qt::UserRole).toString();
        // find index in playlist
        for (int i = 0; i < playlist->mediaCount(); ++i) {
            QUrl u = playlist->media(i).request().url();
            if (u.toLocalFile() == path) {
                playlist->setCurrentIndex(i);
                player->play();
                btnPlay->setText("Pause");
                btnPlay->setIcon(style()->standardIcon(QStyle::SP_MediaPause));
                break;
            }
        }
    }

    void onCurrentIndexChanged(int index) {
        updateTrackLabel(index);
        if (index >= 0 && index < listWidget->count()) {
            listWidget->setCurrentRow(index);
        }
    }

    void onPositionChanged(qint64 pos) {
        if (seeking) return;
        qint64 dur = player->duration();
        if (dur > 0) {
            double frac = (double)pos / (double)dur;
            seekSlider->setValue(int(frac * 1000.0));
        } else {
            seekSlider->setValue(0);
        }
    }

    void onDurationChanged(qint64 dur) {
        Q_UNUSED(dur);
        seekSlider->setEnabled(dur > 0);
    }

    void onError() {
        labelTrack->setText(QString("Playback error: %1").arg(player->errorString()));
    }

private:
    void updateTrackLabel(int index) {
        if (index < 0 || index >= playlist->mediaCount()) {
            labelTrack->setText("No track");
            return;
        }
        QUrl u = playlist->media(index).request().url();
        QString file = u.toLocalFile();

        QVariant titleVar = player->metaData(QMediaMetaData::Title);
        if (titleVar.isValid() && !titleVar.toString().isEmpty()) {
            labelTrack->setText(titleVar.toString());
        } else {
            labelTrack->setText(QFileInfo(file).fileName());
        }
    }

    QMediaPlayer *player;
    QMediaPlaylist *playlist;
    QListWidget *listWidget;
    QPushButton *btnOpen;
    QPushButton *btnPrev;
    QPushButton *btnPlay;
    QPushButton *btnStop;
    QPushButton *btnNext;
    QSlider *seekSlider;
    QSlider *volumeSlider;
    QLabel *labelTrack;
    bool seeking;
};

#include "ymms.moc"

int main(int argc, char *argv[]) {
    QApplication a(argc, argv);
    XmmsClone w;
    w.show();
    return a.exec();
}
