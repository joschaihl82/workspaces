// pd.cpp
// Pd-like single-file prototype (Qt6 + ALSA)
// Patch: ensure every PdObject has a movable NodeItem (ensureNodeItemFor)
// Compile: g++ pd.cpp -o pd $(pkg-config --cflags --libs Qt6Widgets) -lasound -std=c++17 -O2

#include <QApplication>
#include <QMainWindow>
#include <QToolBar>
#include <QGraphicsView>
#include <QGraphicsScene>
#include <QGraphicsObject>
#include <QGraphicsSceneMouseEvent>
#include <QMouseEvent>
#include <QAction>
#include <QMenu>
#include <QMenuBar>
#include <QInputDialog>
#include <QFileDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QDialog>
#include <QFormLayout>
#include <QLineEdit>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>
#include <QPainter>
#include <QStyleOptionGraphicsItem>
#include <QGraphicsPathItem>
#include <QGraphicsSceneHoverEvent>
#include <alsa/asoundlib.h>
#include <atomic>
#include <cmath>
#include <vector>
#include <map>
#include <memory>
#include <functional>
#include <set>
#include <algorithm>
#include <iostream>

static const char* ALSA_DEVICE = "default";
static const int SAMPLE_RATE = 44100;
static const int CHANNELS = 2;
static const int FRAMES = 256;

// Forward declarations
class PdObject;
class PatchScene;
class AudioEngine;

// -------------------- PdObject base & factory --------------------
using PdObjPtr = std::unique_ptr<PdObject>;
struct ObjFactoryEntry { std::function<PdObject*(int)> ctor; QString name; };

class PdObject : public QObject {
    Q_OBJECT
public:
    int id;
    QString type;
    QPointF pos;
    bool isAudio = false;
    std::vector<std::function<void(float)>> controlOuts;
    PdObject(int id_, QString t) : id(id_), type(t) {}
    virtual ~PdObject() {}
    virtual void processAudio(float* buffer, int frames, int channels) { Q_UNUSED(buffer); Q_UNUSED(frames); Q_UNUSED(channels); }
    virtual void receiveFloat(float v) { Q_UNUSED(v); }
    virtual void receiveBang() { }
    virtual QJsonObject toJson() {
        QJsonObject o;
        o["id"] = id;
        o["type"] = type;
        o["x"] = pos.x();
        o["y"] = pos.y();
        return o;
    }
    virtual void fromJson(const QJsonObject &o) {
        pos.setX(o["x"].toDouble());
        pos.setY(o["y"].toDouble());
    }
    void connectControl(std::function<void(float)> cb) { controlOuts.push_back(cb); }
signals:
    void requestUpdate();
};

// Registry
static std::map<QString, ObjFactoryEntry> gFactory;
static void registerObj(const QString &name, std::function<PdObject*(int)> ctor) {
    gFactory[name] = {ctor, name};
}

// -------------------- Concrete objects --------------------
class OscObject : public PdObject {
public:
    double phase = 0.0;
    double freq = 440.0;
    float amp = 0.2f;
    OscObject(int id=0): PdObject(id,"osc~") { isAudio = true; }
    void processAudio(float* buffer, int frames, int channels) override {
        const double twoPi = 2.0*M_PI;
        for(int i=0;i<frames;i++){
            float s = (float)(sin(phase) * amp);
            phase += twoPi * freq / SAMPLE_RATE;
            if(phase > twoPi) phase -= twoPi;
            for(int c=0;c<channels;c++) buffer[i*channels + c] += s;
        }
    }
    void receiveFloat(float v) override { freq = v; }
    QJsonObject toJson() override {
        QJsonObject o = PdObject::toJson();
        o["freq"] = freq;
        o["amp"] = amp;
        return o;
    }
    void fromJson(const QJsonObject &o) override {
        PdObject::fromJson(o);
        if(o.contains("freq")) freq = o["freq"].toDouble();
        if(o.contains("amp")) amp = o["amp"].toDouble();
    }
};

class DacObject : public PdObject {
public:
    std::vector<PdObject*> sources;
    DacObject(int id=0): PdObject(id,"dac~") { isAudio = true; }
    void processAudio(float* buffer, int frames, int channels) override {
        for(auto *s: sources) if(s && s->isAudio) s->processAudio(buffer, frames, channels);
    }
};

class AdcObject : public PdObject {
public:
    float *captureBuffer = nullptr;
    AdcObject(int id=0): PdObject(id,"adc~") { isAudio = true; }
    void processAudio(float* buffer, int frames, int channels) override {
        if(captureBuffer) {
            for(int i=0;i<frames*channels;i++) buffer[i] += captureBuffer[i];
        }
    }
};

class FloatObject : public PdObject {
public:
    float value = 0.0f;
    FloatObject(int id=0): PdObject(id,"float") {}
    void receiveFloat(float v) override {
        value = v;
        for(auto &cb: controlOuts) cb(value);
    }
    QJsonObject toJson() override {
        QJsonObject o = PdObject::toJson();
        o["value"] = value;
        return o;
    }
    void fromJson(const QJsonObject &o) override {
        PdObject::fromJson(o);
        if(o.contains("value")) value = (float)o["value"].toDouble();
    }
};

class BangObject : public PdObject {
public:
    BangObject(int id=0): PdObject(id,"bang") {}
    void trigger() {
        for(auto &cb: controlOuts) cb(1.0f);
    }
    void receiveBang() override { trigger(); }
};

class MetroObject : public PdObject {
public:
    int intervalMs = 500;
    QTimer timer;
    MetroObject(int id=0): PdObject(id,"metro") {
        connect(&timer, &QTimer::timeout, [this](){ this->receiveBang(); });
    }
    void start() { timer.start(intervalMs); }
    void stop() { timer.stop(); }
    void receiveBang() override {
        for(auto &cb: controlOuts) cb(1.0f);
    }
    QJsonObject toJson() override {
        QJsonObject o = PdObject::toJson();
        o["interval"] = intervalMs;
        return o;
    }
    void fromJson(const QJsonObject &o) override {
        PdObject::fromJson(o);
        if(o.contains("interval")) intervalMs = o["interval"].toInt();
    }
};

class AddObject : public PdObject {
public:
    float a=0,b=0;
    AddObject(int id=0): PdObject(id,"+") {}
    void receiveFloat(float v) override {
        a = b; b = v;
        float out = a + b;
        for(auto &cb: controlOuts) cb(out);
    }
};

class MulObject : public PdObject {
public:
    float factor = 1.0f;
    MulObject(int id=0): PdObject(id,"*~") {}
    void receiveFloat(float v) override {
        float out = v * factor;
        for(auto &cb: controlOuts) cb(out);
    }
};

// register builtins
static void registerBuiltins() {
    registerObj("osc~", [](int id){ return new OscObject(id); });
    registerObj("dac~", [](int id){ return new DacObject(id); });
    registerObj("adc~", [](int id){ return new AdcObject(id); });
    registerObj("float", [](int id){ return new FloatObject(id); });
    registerObj("bang", [](int id){ return new BangObject(id); });
    registerObj("metro", [](int id){ return new MetroObject(id); });
    registerObj("+", [](int id){ return new AddObject(id); });
    registerObj("*~", [](int id){ return new MulObject(id); });
}

// -------------------- NodeItem (QGraphicsObject) --------------------
class NodeItem : public QGraphicsObject {
    Q_OBJECT
public:
    PdObject* obj;
    QRectF rect;
    NodeItem(PdObject* o): obj(o) {
        rect = QRectF(0,0,140,48);
        setFlags(QGraphicsItem::ItemIsMovable | QGraphicsItem::ItemIsSelectable | QGraphicsItem::ItemSendsGeometryChanges);
        setAcceptHoverEvents(true);
    }
    QRectF boundingRect() const override { return rect.adjusted(-4,-4,4,4); }
    void paint(QPainter *p, const QStyleOptionGraphicsItem *opt, QWidget *w) override {
        Q_UNUSED(opt); Q_UNUSED(w);
        p->setRenderHint(QPainter::Antialiasing);
        QColor bg = isSelected() ? QColor(200,230,255) : QColor(250,250,250);
        p->setBrush(bg);
        p->setPen(QPen(Qt::black,1));
        p->drawRoundedRect(rect,6,6);
        p->setPen(Qt::black);
        p->drawText(rect.adjusted(6,4,-6,-4), Qt::AlignLeft|Qt::AlignVCenter, obj->type + " (" + QString::number(obj->id) + ")");
        p->setBrush(Qt::black);
        p->drawEllipse(QPointF(rect.left()+6, rect.center().y()), 4,4);
        p->drawEllipse(QPointF(rect.right()-6, rect.center().y()), 4,4);
    }
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override {
        if(change == QGraphicsItem::ItemPositionHasChanged) {
            obj->pos = pos();
            emit moved(this);
        }
        return QGraphicsObject::itemChange(change, value);
    }
    // Prevent overlapping on mouse release by pushing to nearest free grid cell
    void mouseReleaseEvent(QGraphicsSceneMouseEvent *event) override {
        QGraphicsObject::mouseReleaseEvent(event);
        if(scene()) {
            const int stepX = 160;
            const int stepY = 64;
            bool movedAny = false;
            for(int iter=0; iter<50; ++iter) {
                QList<QGraphicsItem*> coll = collidingItems(Qt::IntersectsItemBoundingRect);
                bool hasCollision = false;
                for(auto *it: coll) {
                    if(it == this) continue;
                    if(dynamic_cast<NodeItem*>(it)) { hasCollision = true; break; }
                }
                if(!hasCollision) break;
                QPointF p = pos();
                p.setX(p.x() + stepX);
                if(p.x() > 4000) { p.setX(0); p.setY(p.y() + stepY); }
                setPos(p);
                movedAny = true;
            }
            if(movedAny) emit moved(this);
        }
    }
signals:
    void moved(NodeItem*);
protected:
    void hoverEnterEvent(QGraphicsSceneHoverEvent *event) override {
        Q_UNUSED(event);
        setCursor(Qt::OpenHandCursor);
    }
    void hoverLeaveEvent(QGraphicsSceneHoverEvent *event) override {
        Q_UNUSED(event);
        setCursor(Qt::ArrowCursor);
    }
};

// -------------------- PatchScene (non-overlap placement + robust wiring) --------------------
class PatchScene : public QGraphicsScene {
    Q_OBJECT
public:
    PatchScene() { nextId = 1; tempPath = nullptr; dragSource = nullptr; dragIsOutlet = true; }

    // ensureNodeItemFor: guarantee a NodeItem exists for a PdObject and set flags
    NodeItem* ensureNodeItemFor(PdObject* obj, const QPointF &pos = QPointF()) {
        if(!obj) return nullptr;
        if(nodeMap.count(obj)) {
            NodeItem* ni = nodeMap[obj];
            ni->setFlags(QGraphicsItem::ItemIsMovable | QGraphicsItem::ItemIsSelectable | QGraphicsItem::ItemSendsGeometryChanges);
            ni->setAcceptHoverEvents(true);
            if(!pos.isNull()) ni->setPos(pos);
            return ni;
        }
        NodeItem* ni = new NodeItem(obj);
        ni->setFlags(QGraphicsItem::ItemIsMovable | QGraphicsItem::ItemIsSelectable | QGraphicsItem::ItemSendsGeometryChanges);
        ni->setAcceptHoverEvents(true);
        addItem(ni);
        if(!pos.isNull()) ni->setPos(pos);
        nodeMap[obj] = ni;
        connect(ni, &NodeItem::moved, this, &PatchScene::onNodeMoved);
        return ni;
    }

    PdObject* createObject(const QString &type, const QPointF &preferredPos) {
        if(!gFactory.count(type)) return nullptr;
        int id = nextId++;
        PdObject* o = gFactory[type].ctor(id);
        objects[id] = PdObjPtr(o);

        // find free position on grid near preferredPos
        QPointF pos = findFreePosition(preferredPos);
        NodeItem *ni = ensureNodeItemFor(o, pos);
        o->pos = ni->pos();
        if(type == "metro") {
            MetroObject* m = dynamic_cast<MetroObject*>(o);
            if(m) m->start();
        }
        if(type == "dac~") {
            dacs.push_back(dynamic_cast<DacObject*>(o));
        }
        return o;
    }

    // grid search: try cells in rows/cols until free
    QPointF findFreePosition(const QPointF &preferred) {
        const int gridX = 160;
        const int gridY = 80;
        int startCol = std::max(0, int(preferred.x()) / gridX);
        int startRow = std::max(0, int(preferred.y()) / gridY);
        for(int radius=0; radius<50; ++radius) {
            for(int dx=-radius; dx<=radius; ++dx) {
                for(int dy=-radius; dy<=radius; ++dy) {
                    if(std::abs(dx) != radius && std::abs(dy) != radius) continue;
                    int col = startCol + dx;
                    int row = startRow + dy;
                    if(col < 0 || row < 0) continue;
                    QPointF candidate(col * gridX + 20, row * gridY + 20);
                    QRectF candRect(candidate, QSizeF(140,48));
                    bool ok = true;
                    for(auto &kv: nodeMap) {
                        NodeItem* ni = kv.second;
                        QRectF r = ni->mapToScene(ni->rect).boundingRect();
                        if(r.intersects(candRect)) { ok = false; break; }
                    }
                    if(ok) return candidate;
                }
            }
        }
        return preferred;
    }

    void clearAll() {
        clear();
        objects.clear();
        nodeMap.clear();
        controlConnections.clear();
        audioConnections.clear();
        dacs.clear();
        nextId = 1;
    }

    void connectControl(PdObject* src, PdObject* dest) {
        if(!src || !dest) return;
        for(auto &c: controlConnections) if(c.first==src && c.second==dest) return;
        src->connectControl([dest](float v){ dest->receiveFloat(v); });
        controlConnections.push_back({src,dest});
        update();
    }
    void connectAudio(PdObject* src, PdObject* dest) {
        if(!src || !dest) return;
        for(auto &c: audioConnections) if(c.first==src && c.second==dest) return;
        DacObject* d = dynamic_cast<DacObject*>(dest);
        if(d) d->sources.push_back(src);
        audioConnections.push_back({src,dest});
        update();
    }

    void removeControlConnection(PdObject* a, PdObject* b) {
        controlConnections.erase(std::remove_if(controlConnections.begin(), controlConnections.end(),
            [&](const std::pair<PdObject*,PdObject*>&p){ return p.first==a && p.second==b; }), controlConnections.end());
        update();
    }
    void removeAudioConnection(PdObject* a, PdObject* b) {
        audioConnections.erase(std::remove_if(audioConnections.begin(), audioConnections.end(),
            [&](const std::pair<PdObject*,PdObject*>&p){ return p.first==a && p.second==b; }), audioConnections.end());
        DacObject* d = dynamic_cast<DacObject*>(b);
        if(d) d->sources.erase(std::remove(d->sources.begin(), d->sources.end(), a), d->sources.end());
        update();
    }

    PdObject* hitOutlet(const QPointF &scenePos) {
        for(auto &p: nodeMap) {
            NodeItem* ni = p.second;
            QPointF outlet = ni->mapToScene(QPointF(ni->rect.right()-6, ni->rect.center().y()));
            if(QLineF(outlet, scenePos).length() < 10) return p.first;
        }
        return nullptr;
    }
    PdObject* hitInlet(const QPointF &scenePos) {
        for(auto &p: nodeMap) {
            NodeItem* ni = p.second;
            QPointF inlet = ni->mapToScene(QPointF(ni->rect.left()+6, ni->rect.center().y()));
            if(QLineF(inlet, scenePos).length() < 10) return p.first;
        }
        return nullptr;
    }

    QPointF outletPos(PdObject* o) {
        if(!nodeMap.count(o)) return QPointF();
        NodeItem* ni = nodeMap[o];
        return ni->mapToScene(QPointF(ni->rect.right()-6, ni->rect.center().y()));
    }
    QPointF inletPos(PdObject* o) {
        if(!nodeMap.count(o)) return QPointF();
        NodeItem* ni = nodeMap[o];
        return ni->mapToScene(QPointF(ni->rect.left()+6, ni->rect.center().y()));
    }

    void drawBackground(QPainter *p, const QRectF &r) override {
        Q_UNUSED(r);
        p->setPen(QPen(Qt::blue,2));
        for(auto &c: controlConnections) {
            NodeItem* a = nodeMap[c.first];
            NodeItem* b = nodeMap[c.second];
            if(a && b) {
                QPointF pa = outletPos(c.first);
                QPointF pb = inletPos(c.second);
                QPainterPath path(pa);
                QPointF mid = (pa + pb) / 2;
                path.cubicTo(QPointF(mid.x(), pa.y()), QPointF(mid.x(), pb.y()), pb);
                p->drawPath(path);
            }
        }
        p->setPen(QPen(Qt::darkGreen,2));
        for(auto &c: audioConnections) {
            NodeItem* a = nodeMap[c.first];
            NodeItem* b = nodeMap[c.second];
            if(a && b) {
                QPointF pa = outletPos(c.first);
                QPointF pb = inletPos(c.second);
                QPainterPath path(pa);
                QPointF mid = (pa + pb) / 2;
                path.cubicTo(QPointF(mid.x(), pa.y()), QPointF(mid.x(), pb.y()), pb);
                p->drawPath(path);
            }
        }
    }

protected:
    void mousePressEvent(QGraphicsSceneMouseEvent *event) override {
        if(event->button() == Qt::LeftButton) {
            QPointF pos = event->scenePos();
            PdObject* out = hitOutlet(pos);
            PdObject* in = hitInlet(pos);
            if(out || in) {
                if(out && (!in || QLineF(outletPos(out), pos).length() < QLineF(inletPos(in), pos).length())) {
                    dragSource = out;
                    dragIsOutlet = true;
                    dragStartPos = outletPos(out);
                } else {
                    dragSource = in;
                    dragIsOutlet = false;
                    dragStartPos = inletPos(in);
                }
                if(tempPath) { removeItem(tempPath); delete tempPath; tempPath = nullptr; }
                tempPath = new QGraphicsPathItem();
                tempPath->setPen(QPen(Qt::red, 2, Qt::DashLine));
                addItem(tempPath);
                event->accept();
                return;
            }
        } else if(event->button() == Qt::RightButton) {
            QPointF pos = event->scenePos();
            for(auto it = controlConnections.begin(); it != controlConnections.end(); ++it) {
                QPointF pa = outletPos(it->first);
                QPointF pb = inletPos(it->second);
                QPainterPath path(pa);
                QPointF mid = (pa + pb) / 2;
                path.cubicTo(QPointF(mid.x(), pa.y()), QPointF(mid.x(), pb.y()), pb);
                QPainterPathStroker s; s.setWidth(8);
                if(s.createStroke(path).contains(pos)) {
                    removeControlConnection(it->first, it->second);
                    event->accept();
                    return;
                }
            }
            for(auto it = audioConnections.begin(); it != audioConnections.end(); ++it) {
                QPointF pa = outletPos(it->first);
                QPointF pb = inletPos(it->second);
                QPainterPath path(pa);
                QPointF mid = (pa + pb) / 2;
                path.cubicTo(QPointF(mid.x(), pa.y()), QPointF(mid.x(), pb.y()), pb);
                QPainterPathStroker s; s.setWidth(8);
                if(s.createStroke(path).contains(pos)) {
                    removeAudioConnection(it->first, it->second);
                    event->accept();
                    return;
                }
            }
        }
        QGraphicsScene::mousePressEvent(event);
    }

    void mouseMoveEvent(QGraphicsSceneMouseEvent *event) override {
        if(tempPath && dragSource) {
            QPointF cur = event->scenePos();
            QPainterPath path(dragStartPos);
            QPointF mid = (dragStartPos + cur) / 2;
            path.cubicTo(QPointF(mid.x(), dragStartPos.y()), QPointF(mid.x(), cur.y()), cur);
            tempPath->setPath(path);
            event->accept();
            return;
        }
        QGraphicsScene::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QGraphicsSceneMouseEvent *event) override {
        if(tempPath && dragSource) {
            QPointF pos = event->scenePos();
            PdObject* outHit = hitOutlet(pos);
            PdObject* inHit = hitInlet(pos);
            if(dragIsOutlet) {
                if(inHit && inHit != dragSource) {
                    if(dragSource->isAudio && dynamic_cast<DacObject*>(inHit)) connectAudio(dragSource, inHit);
                    else connectControl(dragSource, inHit);
                }
            } else {
                if(outHit && outHit != dragSource) {
                    if(outHit->isAudio && dynamic_cast<DacObject*>(dragSource)) connectAudio(outHit, dragSource);
                    else connectControl(outHit, dragSource);
                }
            }
            if(tempPath) { removeItem(tempPath); delete tempPath; tempPath = nullptr; }
            dragSource = nullptr;
            event->accept();
            return;
        }
        QGraphicsScene::mouseReleaseEvent(event);
    }

private slots:
    void onNodeMoved(NodeItem* ni) {
        Q_UNUSED(ni);
        update();
    }

public:
    std::map<int,PdObjPtr> objects;
    std::map<PdObject*, NodeItem*> nodeMap;
    std::vector<std::pair<PdObject*,PdObject*>> controlConnections;
    std::vector<std::pair<PdObject*,PdObject*>> audioConnections;
    std::vector<DacObject*> dacs;

private:
    int nextId;
    QGraphicsPathItem* tempPath;
    PdObject* dragSource;
    bool dragIsOutlet;
    QPointF dragStartPos;
};

// -------------------- AudioEngine (QThread + ALSA) --------------------
class AudioEngine : public QThread {
    Q_OBJECT
public:
    AudioEngine(PatchScene *scene_) : scene(scene_) {
        mixBuffer = new float[FRAMES * CHANNELS];
        captureBuffer = new float[FRAMES * CHANNELS];
    }
    ~AudioEngine() {
        delete[] mixBuffer;
        delete[] captureBuffer;
    }

    void buildAudioOrder() {
        audioOrder.clear();
        for(auto &kv: scene->objects) {
            PdObject* p = kv.second.get();
            if(p->isAudio && !dynamic_cast<DacObject*>(p)) audioOrder.push_back(p);
        }
        for(auto *d: scene->dacs) audioOrder.push_back(d);
    }

    void run() override {
        snd_pcm_t *playHandle = nullptr;
        snd_pcm_t *capHandle = nullptr;
        snd_pcm_hw_params_t *params = nullptr;
        int dir = 0;
        int rc;

        rc = snd_pcm_open(&playHandle, ALSA_DEVICE, SND_PCM_STREAM_PLAYBACK, 0);
        if(rc < 0) { fprintf(stderr,"ALSA play open error: %s\n", snd_strerror(rc)); return; }
        snd_pcm_hw_params_malloc(&params);
        snd_pcm_hw_params_any(playHandle, params);
        snd_pcm_hw_params_set_access(playHandle, params, SND_PCM_ACCESS_RW_INTERLEAVED);
        snd_pcm_hw_params_set_format(playHandle, params, SND_PCM_FORMAT_FLOAT_LE);
        snd_pcm_hw_params_set_channels(playHandle, params, CHANNELS);
        unsigned int rate = SAMPLE_RATE;
        snd_pcm_hw_params_set_rate_near(playHandle, params, &rate, &dir);
        snd_pcm_uframes_t frames = FRAMES;
        snd_pcm_hw_params_set_period_size_near(playHandle, params, &frames, &dir);
        snd_pcm_hw_params(playHandle, params);
        snd_pcm_hw_params_free(params);
        snd_pcm_prepare(playHandle);

        rc = snd_pcm_open(&capHandle, ALSA_DEVICE, SND_PCM_STREAM_CAPTURE, 0);
        if(rc < 0) {
            fprintf(stderr,"ALSA capture open failed (continuing without capture): %s\n", snd_strerror(rc));
            capHandle = nullptr;
        } else {
            snd_pcm_hw_params_malloc(&params);
            snd_pcm_hw_params_any(capHandle, params);
            snd_pcm_hw_params_set_access(capHandle, params, SND_PCM_ACCESS_RW_INTERLEAVED);
            snd_pcm_hw_params_set_format(capHandle, params, SND_PCM_FORMAT_FLOAT_LE);
            snd_pcm_hw_params_set_channels(capHandle, params, CHANNELS);
            snd_pcm_hw_params_set_rate_near(capHandle, params, &rate, &dir);
            snd_pcm_hw_params_set_period_size_near(capHandle, params, &frames, &dir);
            snd_pcm_hw_params(capHandle, params);
            snd_pcm_hw_params_free(params);
            snd_pcm_prepare(capHandle);
        }

        running = true;
        while(running) {
            for(int i=0;i<FRAMES*CHANNELS;i++) mixBuffer[i] = 0.0f;
            if(capHandle) {
                snd_pcm_sframes_t r = snd_pcm_readi(capHandle, captureBuffer, FRAMES);
                if(r < 0) { r = snd_pcm_recover(capHandle, r, 0); }
                if(r < 0) {
                    fprintf(stderr,"ALSA capture error: %s\n", snd_strerror((int)r));
                    for(int i=0;i<FRAMES*CHANNELS;i++) captureBuffer[i] = 0.0f;
                }
            } else {
                for(int i=0;i<FRAMES*CHANNELS;i++) captureBuffer[i] = 0.0f;
            }

            for(auto &kv: scene->objects) {
                PdObject* p = kv.second.get();
                AdcObject* adc = dynamic_cast<AdcObject*>(p);
                if(adc) adc->captureBuffer = captureBuffer;
            }

            buildAudioOrder();
            for(PdObject* p: audioOrder) {
                p->processAudio(mixBuffer, FRAMES, CHANNELS);
            }

            snd_pcm_sframes_t written = snd_pcm_writei(playHandle, mixBuffer, FRAMES);
            if(written < 0) {
                written = snd_pcm_recover(playHandle, written, 0);
            }
            if(written < 0) {
                fprintf(stderr,"ALSA write error: %s\n", snd_strerror((int)written));
                break;
            }
        }

        if(capHandle) { snd_pcm_drain(capHandle); snd_pcm_close(capHandle); }
        snd_pcm_drain(playHandle); snd_pcm_close(playHandle);
    }

    void stopEngine() { running = false; wait(); }

private:
    PatchScene *scene;
    float *mixBuffer;
    float *captureBuffer;
    std::vector<PdObject*> audioOrder;
    std::atomic<bool> running{false};
};

// -------------------- Inspector dialog --------------------
class Inspector : public QDialog {
    Q_OBJECT
public:
    Inspector(PdObject* obj, QWidget *parent=nullptr) : QDialog(parent), obj(obj) {
        setWindowTitle("Inspector - " + obj->type);
        QFormLayout *f = new QFormLayout(this);
        f->addRow(new QLabel("Type: " + obj->type));
        f->addRow(new QLabel("ID: " + QString::number(obj->id)));
        if(obj->type == "osc~") {
            OscObject* o = static_cast<OscObject*>(obj);
            freqEdit = new QLineEdit(QString::number(o->freq));
            ampEdit = new QLineEdit(QString::number(o->amp));
            f->addRow("freq", freqEdit);
            f->addRow("amp", ampEdit);
        } else if(obj->type == "metro") {
            MetroObject* m = static_cast<MetroObject*>(obj);
            intervalEdit = new QLineEdit(QString::number(m->intervalMs));
            f->addRow("interval ms", intervalEdit);
        } else if(obj->type == "*~") {
            MulObject* m = static_cast<MulObject*>(obj);
            factorEdit = new QLineEdit(QString::number(m->factor));
            f->addRow("factor", factorEdit);
        } else if(obj->type == "float") {
            FloatObject* fl = static_cast<FloatObject*>(obj);
            valueEdit = new QLineEdit(QString::number(fl->value));
            f->addRow("value", valueEdit);
        }
        QPushButton *ok = new QPushButton("OK");
        f->addRow(ok);
        connect(ok, &QPushButton::clicked, this, &Inspector::applyAndClose);
    }
private slots:
    void applyAndClose() {
        if(obj->type == "osc~") {
            OscObject* o = static_cast<OscObject*>(obj);
            o->freq = freqEdit->text().toDouble();
            o->amp = ampEdit->text().toFloat();
        } else if(obj->type == "metro") {
            MetroObject* m = static_cast<MetroObject*>(obj);
            m->intervalMs = intervalEdit->text().toInt();
            m->stop(); m->start();
        } else if(obj->type == "*~") {
            MulObject* m = static_cast<MulObject*>(obj);
            m->factor = factorEdit->text().toFloat();
        } else if(obj->type == "float") {
            FloatObject* fl = static_cast<FloatObject*>(obj);
            fl->value = valueEdit->text().toFloat();
        }
        accept();
    }
private:
    PdObject* obj;
    QLineEdit *freqEdit=nullptr, *ampEdit=nullptr, *intervalEdit=nullptr, *factorEdit=nullptr, *valueEdit=nullptr;
};

// -------------------- MainWindow --------------------
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow() {
        registerBuiltins();
        scene = new PatchScene();
        view = new QGraphicsView(scene);
        setCentralWidget(view);
        createToolbar();
        createMenu();
        setWindowTitle("pd.cpp - movable objects patch applied");
        resize(1100,700);

        PdObject* d = scene->createObject("dac~", QPointF(600,200));
        NodeItem* ni = scene->nodeMap[d];
        ni->setPos(600,200);
    }

    void createToolbar() {
        QToolBar *tb = addToolBar("Objects");
        QStringList objs = {"bang","float","metro","osc~","+","*~","dac~","adc~","print"};
        for(const QString &o: objs) {
            QAction *a = tb->addAction(o);
            connect(a, &QAction::triggered, this, [this,o](){
                QPointF center = view->mapToScene(view->viewport()->rect().center());
                PdObject* p = scene->createObject(o, center);
                NodeItem* ni = scene->nodeMap[p];
                ni->setPos(ni->pos()); // already placed by findFreePosition
            });
        }
    }
    void createMenu() {
        QMenu *file = menuBar()->addMenu("File");
        QAction *save = file->addAction("Save Patch");
        QAction *load = file->addAction("Load Patch");
        connect(save, &QAction::triggered, this, &MainWindow::savePatch);
        connect(load, &QAction::triggered, this, &MainWindow::loadPatch);
        view->setMouseTracking(true);
        view->viewport()->installEventFilter(this);
    }

    bool eventFilter(QObject *o, QEvent *e) override {
        if(o == view->viewport() && e->type() == QEvent::MouseButtonDblClick) {
            QMouseEvent *me = static_cast<QMouseEvent*>(e);
            QPointF scenePos = view->mapToScene(me->pos());
            for(auto &kv: scene->nodeMap) {
                NodeItem* ni = kv.second;
                QRectF nodeRect = ni->mapToScene(ni->rect).boundingRect();
                if(nodeRect.contains(scenePos)) {
                    Inspector dlg(kv.first);
                    dlg.exec();
                    return true;
                }
            }
        }
        return QMainWindow::eventFilter(o,e);
    }

    void savePatch() {
        QString fn = QFileDialog::getSaveFileName(this, "Save Patch", "", "JSON Files (*.json)");
        if(fn.isEmpty()) return;
        QJsonObject root;
        QJsonArray objs;
        for(auto &kv: scene->objects) {
            QJsonObject o = kv.second->toJson();
            objs.append(o);
        }
        root["objects"] = objs;
        QJsonArray ctrl;
        for(auto &c: scene->controlConnections) {
            QJsonObject o; o["src"] = c.first->id; o["dst"] = c.second->id; ctrl.append(o);
        }
        root["control"] = ctrl;
        QJsonArray aud;
        for(auto &c: scene->audioConnections) {
            QJsonObject o; o["src"] = c.first->id; o["dst"] = c.second->id; aud.append(o);
        }
        root["audio"] = aud;
        QFile f(fn);
        if(f.open(QIODevice::WriteOnly)) {
            f.write(QJsonDocument(root).toJson());
            f.close();
        }
    }

    void loadPatch() {
        QString fn = QFileDialog::getOpenFileName(this, "Load Patch", "", "JSON Files (*.json)");
        if(fn.isEmpty()) return;
        QFile f(fn);
        if(!f.open(QIODevice::ReadOnly)) return;
        QByteArray data = f.readAll();
        f.close();
        QJsonDocument doc = QJsonDocument::fromJson(data);
        if(!doc.isObject()) return;
        scene->clearAll();
        QJsonObject root = doc.object();
        QMap<int,PdObject*> idmap;
        QJsonArray objs = root["objects"].toArray();
        for(auto v: objs) {
            QJsonObject o = v.toObject();
            QString type = o["type"].toString();
            QPointF pos(o["x"].toDouble(), o["y"].toDouble());
            PdObject* p = scene->createObject(type, pos);
            p->fromJson(o);
            idmap[p->id] = p;
            // ensure NodeItem exists and set position
            NodeItem* ni = scene->ensureNodeItemFor(p, pos);
            ni->setPos(pos);
        }
        QJsonArray ctrl = root["control"].toArray();
        for(auto v: ctrl) {
            QJsonObject o = v.toObject();
            int s = o["src"].toInt(), d = o["dst"].toInt();
            if(idmap.contains(s) && idmap.contains(d)) scene->connectControl(idmap[s], idmap[d]);
        }
        QJsonArray aud = root["audio"].toArray();
        for(auto v: aud) {
            QJsonObject o = v.toObject();
            int s = o["src"].toInt(), d = o["dst"].toInt();
            if(idmap.contains(s) && idmap.contains(d)) scene->connectAudio(idmap[s], idmap[d]);
        }
    }

    PatchScene *scene;
    QGraphicsView *view;
};

// -------------------- main --------------------
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    MainWindow w;
    w.show();

    AudioEngine engine(w.scene);
    engine.start();

    int ret = app.exec();
    engine.stopEngine();
    return ret;
}

#include "pd.moc"
