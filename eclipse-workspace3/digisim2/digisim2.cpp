// digisim2.cpp
// Qt6 Digitalschaltungssimulator (amalgamated)
// - single-file implementation with model, view, and interactive wiring
// - drag & drop wiring with animated DragLineItem
// - ConnectionItem (Bezier), PinHighlight, animated connect
// - uses QGraphicsScene/View, object-oriented model
//
// Build with CMake that generates digisim2.moc (see earlier CMakeLists.txt).
//
// Note: This is a compact but readable prototype. For larger projects,
// split into headers/source files and refine memory/ownership patterns.

#include <QApplication>
#include <QMainWindow>
#include <QGraphicsView>
#include <QGraphicsScene>
#include <QGraphicsItem>
#include <QGraphicsObject>
#include <QGraphicsPathItem>
#include <QGraphicsEllipseItem>
#include <QGraphicsSceneMouseEvent>
#include <QMouseEvent>
#include <QToolBar>
#include <QDockWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QTimer>
#include <QLabel>
#include <QPainter>
#include <QFont>
#include <QPropertyAnimation>
#include <QParallelAnimationGroup>
#include <QEasingCurve>
#include <QPen>
#include <QBrush>
#include <QColor>
#include <QDebug>

#include <memory>
#include <list>
#include <vector>
#include <cstdint>
#include <sstream>
#include <iomanip>

using u64 = uint64_t;
using NodePtr = std::shared_ptr<struct Node>;

/* -------------------------
   Model: Node, Gate hierarchy
   ------------------------- */

struct Node {
    u64 value = 0;
};

class Gate {
public:
    explicit Gate(QString name, int inputs)
        : name_(std::move(name)), inputs_(inputs), output_(std::make_shared<Node>()) {}
    virtual ~Gate() = default;

    virtual u64 evaluate() = 0;        // combinational evaluation
    virtual void onClock() {}          // sequential update on clock (optional)

    QString name() const { return name_; }
    int inputCount() const { return static_cast<int>(inputs_.size()); }

    std::vector<NodePtr> inputs_;     // may contain nullptr for unconnected pins
    NodePtr output_;
    u64 lastOutput() const { return last_output_; }
    void setLastOutput(u64 v) { last_output_ = v; }

protected:
    QString name_;
    u64 last_output_ = 0;
};

/* Concrete gates (64-bit bus semantics) */

class WireGate : public Gate {
public: WireGate() : Gate("WIRE",1) {}
    u64 evaluate() override { return inputs_[0] ? inputs_[0]->value : 0ULL; }
};

class NandGate : public Gate {
public: NandGate() : Gate("NAND",2) {}
    u64 evaluate() override {
        u64 a = inputs_[0] ? inputs_[0]->value : 0ULL;
        u64 b = inputs_[1] ? inputs_[1]->value : 0ULL;
        return ~(a & b);
    }
};

class AndGate : public Gate {
public: AndGate() : Gate("AND",2) {}
    u64 evaluate() override {
        u64 a = inputs_[0] ? inputs_[0]->value : 0ULL;
        u64 b = inputs_[1] ? inputs_[1]->value : 0ULL;
        return a & b;
    }
};

class OrGate : public Gate {
public: OrGate() : Gate("OR",2) {}
    u64 evaluate() override {
        u64 a = inputs_[0] ? inputs_[0]->value : 0ULL;
        u64 b = inputs_[1] ? inputs_[1]->value : 0ULL;
        return a | b;
    }
};

class XorGate : public Gate {
public: XorGate() : Gate("XOR",2) {}
    u64 evaluate() override {
        u64 a = inputs_[0] ? inputs_[0]->value : 0ULL;
        u64 b = inputs_[1] ? inputs_[1]->value : 0ULL;
        return a ^ b;
    }
};

class NotGate : public Gate {
public: NotGate() : Gate("NOT",1) {}
    u64 evaluate() override {
        u64 a = inputs_[0] ? inputs_[0]->value : 0ULL;
        return ~a;
    }
};

class RegGate : public Gate {
public:
    RegGate() : Gate("REG",1), state_(0) {}
    u64 evaluate() override { return state_; }
    void onClock() override {
        u64 in = inputs_[0] ? inputs_[0]->value : 0ULL;
        state_ = in;
    }
private:
    u64 state_;
};

class SwitchGate : public Gate {
public:
    SwitchGate() : Gate("SWITCH",0), state_(false) {}
    u64 evaluate() override { return state_ ? ~0ULL : 0ULL; }
    void toggle() { state_ = !state_; }
    void setState(bool s) { state_ = s; }
    bool state() const { return state_; }
private:
    bool state_;
};

class LedGate : public Gate {
public: LedGate() : Gate("LED",1) {}
    u64 evaluate() override { return inputs_[0] ? inputs_[0]->value : 0ULL; }
};

class ClkGate : public Gate {
public:
    ClkGate() : Gate("CLK",0), state_(false) {}
    u64 evaluate() override { return state_ ? 1ULL : 0ULL; }
    void toggle() { state_ = !state_; }
    bool state() const { return state_; }
private:
    bool state_;
};

class IncGate : public Gate {
public: IncGate() : Gate("INC",1) {}
    u64 evaluate() override { u64 a = inputs_[0] ? inputs_[0]->value : 0ULL; return a + 1ULL; }
};

/* -------------------------
   Simulator: propagation & clock
   ------------------------- */

class Simulator {
public:
    void addGate(std::shared_ptr<Gate> g) { gates_.push_back(g); }
    void removeGate(const std::shared_ptr<Gate>& g) {
        gates_.remove_if([&](const std::shared_ptr<Gate>& x){ return x == g; });
    }

    // iterative propagation until stable
    void step() {
        const int MAX_ITER = 128;
        for (int iter=0; iter<MAX_ITER; ++iter) {
            bool changed = false;
            for (auto &g : gates_) {
                u64 out = g->evaluate();
                if (out != g->lastOutput()) {
                    g->setLastOutput(out);
                    if (g->output_) g->output_->value = out;
                    changed = true;
                }
            }
            if (!changed) break;
        }
    }

    // clock: call onClock for sequential elements, then propagate
    void clock() {
        for (auto &g : gates_) g->onClock();
        // update outputs after clock
        for (auto &g : gates_) {
            u64 out = g->evaluate();
            g->setLastOutput(out);
            if (g->output_) g->output_->value = out;
        }
        step();
    }

    std::list<std::shared_ptr<Gate>> gates_;
};

/* -------------------------
   View: Graphics items for gates, pins, connections
   ------------------------- */

/*
 GateItem: QGraphicsObject so we can use signals/slots if needed and map properties.
 Provides:
  - boundingRect / paint
  - methods to get scene positions of input/output pins
  - hit detection for input pin by scene position
*/

class GateItem : public QGraphicsObject {
    Q_OBJECT
public:
    explicit GateItem(std::shared_ptr<Gate> gate, QGraphicsItem *parent = nullptr)
        : QGraphicsObject(parent), gate_(std::move(gate)), rect_(0,0,160,72)
    {
        setFlags(ItemIsSelectable | ItemIsMovable);
        setAcceptHoverEvents(true);
    }

    QRectF boundingRect() const override { return rect_.adjusted(-8,-8,8,8); }

    void paint(QPainter *p, const QStyleOptionGraphicsItem *opt, QWidget *w) override {
        Q_UNUSED(opt); Q_UNUSED(w);
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(Qt::black);
        p->setBrush(isSelected() ? QColor(0x88,0xcc,0xff) : Qt::white);
        p->drawRect(rect_);
        QFont f = p->font(); f.setPointSize(9); p->setFont(f);
        p->drawText(rect_.adjusted(8,6,-6,-6), Qt::AlignLeft | Qt::AlignTop, gate_->name());

        // draw inputs
        int n = gate_->inputCount();
        for (int i=0;i<n;i++){
            qreal py = rect_.top() + 18 + i * (rect_.height()/(n+1));
            p->drawLine(rect_.left()-14, py, rect_.left(), py);
            p->setBrush(Qt::white);
            p->drawEllipse(QPointF(rect_.left()-16, py), 5,5);
        }
        // output
        qreal py = rect_.center().y();
        p->drawLine(rect_.right(), py, rect_.right()+14, py);
        p->drawEllipse(QPointF(rect_.right()+14, py), 5,5);

        // special visuals
        if (gate_->name() == "SWITCH") {
            auto sw = std::dynamic_pointer_cast<SwitchGate>(gate_);
            p->drawText(rect_.adjusted(8,26,-6,-6), Qt::AlignLeft | Qt::AlignTop,
                        QString("state: %1").arg(sw && sw->state() ? "1":"0"));
        } else if (gate_->name() == "LED") {
            u64 v = gate_->lastOutput();
            QColor c = v ? QColor(0x00,0xcc,0x00) : QColor(0xcc,0x00,0x00);
            p->setBrush(c);
            p->drawEllipse(QPointF(rect_.right()-34, rect_.center().y()), 12,12);
            p->setBrush(Qt::NoBrush);
            std::ostringstream ss;
            ss << "0x" << std::hex << std::setw(16) << std::setfill('0') << gate_->lastOutput();
            p->drawText(rect_.adjusted(8,36,-6,-6), Qt::AlignLeft | Qt::AlignBottom, QString::fromStdString(ss.str()));
        } else if (gate_->name() == "CLK") {
            auto clk = std::dynamic_pointer_cast<ClkGate>(gate_);
            QColor c = clk && clk->state() ? QColor(0x00,0xcc,0x00) : QColor(0xcc,0x00,0x00);
            p->setBrush(c);
            p->drawRect(rect_.right()-30, rect_.top()+8, 16,16);
            p->setBrush(Qt::NoBrush);
        }
    }

    // scene position of output pin
    QPointF outputPinScenePos() const {
        qreal py = rect_.center().y();
        QPointF local(rect_.right()+14, py);
        return mapToScene(local);
    }

    // scene position of input pin index
    QPointF inputPinScenePos(int index) const {
        int n = gate_->inputCount();
        if (index < 0) index = 0;
        if (index >= n) index = n-1;
        qreal py = rect_.top() + 18 + index * (rect_.height()/(n+1));
        QPointF local(rect_.left()-16, py);
        return mapToScene(local);
    }

    // hit test for input pin by scene position; returns pin index or -1
    int hitInputPin(const QPointF &scenePos) const {
        QPointF local = mapFromScene(scenePos);
        int n = gate_->inputCount();
        for (int i=0;i<n;i++){
            qreal py = rect_.top() + 18 + i * (rect_.height()/(n+1));
            QPointF pinPos(rect_.left()-16, py);
            if (QLineF(local, pinPos).length() <= 10.0) return i;
        }
        return -1;
    }

    std::shared_ptr<Gate> gate() const { return gate_; }

private:
    std::shared_ptr<Gate> gate_;
    QRectF rect_;
};

/* DragLineItem: temporary animated line during drag (QGraphicsObject to support Q_PROPERTY) */

class DragLineItem : public QGraphicsObject {
    Q_OBJECT
    Q_PROPERTY(QPointF endPoint READ endPoint WRITE setEndPoint)
    Q_PROPERTY(qreal lineWidth READ lineWidth WRITE setLineWidth)
public:
    explicit DragLineItem(const QPointF &start, QGraphicsItem *parent = nullptr)
        : QGraphicsObject(parent), m_start(start), m_end(start), m_lineWidth(6.0)
    {
        setZValue(1000);
    }

    QRectF boundingRect() const override {
        qreal pen = m_lineWidth + 6;
        QRectF r = QRectF(m_start, m_end).normalized().adjusted(-pen,-pen,pen,pen);
        return r;
    }

    void paint(QPainter *p, const QStyleOptionGraphicsItem*, QWidget*) override {
        p->setRenderHint(QPainter::Antialiasing);
        QPen pen(QColor(0,150,255,220));
        pen.setWidthF(m_lineWidth);
        pen.setCapStyle(Qt::RoundCap);
        pen.setJoinStyle(Qt::RoundJoin);
        p->setPen(pen);
        QPointF c1 = m_start + QPointF(60, 0);
        QPointF c2 = m_end + QPointF(-60, 0);
        QPainterPath path(m_start);
        path.cubicTo(c1, c2, m_end);
        p->drawPath(path);
    }

    QPointF endPoint() const { return m_end; }
    void setEndPoint(const QPointF &p) {
        prepareGeometryChange();
        m_end = p;
        update();
    }

    qreal lineWidth() const { return m_lineWidth; }
    void setLineWidth(qreal w) { m_lineWidth = w; update(); }

    void animateTo(const QPointF &target, int ms = 220) {
        QPropertyAnimation *anim = new QPropertyAnimation(this, "endPoint");
        anim->setDuration(ms);
        anim->setStartValue(m_end);
        anim->setEndValue(target);
        anim->setEasingCurve(QEasingCurve::OutCubic);
        connect(anim, &QPropertyAnimation::finished, anim, &QObject::deleteLater);
        anim->start(QAbstractAnimation::DeleteWhenStopped);

        QPropertyAnimation *w = new QPropertyAnimation(this, "lineWidth");
        w->setDuration(ms);
        w->setStartValue(m_lineWidth);
        w->setEndValue(2.5);
        w->setEasingCurve(QEasingCurve::OutCubic);
        connect(w, &QPropertyAnimation::finished, w, &QObject::deleteLater);
        w->start(QAbstractAnimation::DeleteWhenStopped);
    }

    QPointF startPoint() const { return m_start; }

private:
    QPointF m_start;
    QPointF m_end;
    qreal m_lineWidth;
};

/* ConnectionItem: persistent connection drawn as cubic Bezier path */

class ConnectionItem : public QGraphicsPathItem {
public:
    ConnectionItem(const QPointF &from, const QPointF &to, QGraphicsItem *parent = nullptr)
        : QGraphicsPathItem(parent), from_(from), to_(to)
    {
        setZValue(500);
        QPen pen(QColor(30,120,220));
        pen.setWidthF(2.8);
        pen.setCapStyle(Qt::RoundCap);
        setPen(pen);
        updatePath();
    }

    void updatePath() {
        QPointF c1 = from_ + QPointF(60, 0);
        QPointF c2 = to_ + QPointF(-60, 0);
        QPainterPath p(from_);
        p.cubicTo(c1, c2, to_);
        setPath(p);
    }

    void setEndpoints(const QPointF &from, const QPointF &to) {
        from_ = from; to_ = to;
        updatePath();
    }

    // optional: pulse animation for active signal (not implemented here)
private:
    QPointF from_;
    QPointF to_;
};

/* PinHighlightItem: small glowing circle to indicate valid target pin */

class PinHighlightItem : public QGraphicsEllipseItem {
public:
    PinHighlightItem(QGraphicsItem *parent = nullptr)
        : QGraphicsEllipseItem(parent)
    {
        setRect(-10,-10,20,20);
        setBrush(QColor(0,200,255,160));
        setPen(Qt::NoPen);
        setZValue(1200);
        setVisible(false);
    }

    void showAt(const QPointF &scenePos) {
        setPos(scenePos);
        setVisible(true);
        // small scale animation could be added
    }
    void hideNow() { setVisible(false); }
};

/* -------------------------
   MainWindow: UI & interactions
   ------------------------- */

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow(QWidget *parent=nullptr)
        : QMainWindow(parent), simulator_(std::make_unique<Simulator>())
    {
        scene_ = new QGraphicsScene(this);
        view_ = new QGraphicsView(scene_);
        view_->setRenderHint(QPainter::Antialiasing);
        setCentralWidget(view_);

        createToolbar();
        createPaletteDock();

        timer_ = new QTimer(this);
        connect(timer_, &QTimer::timeout, this, &MainWindow::onRunTick);

        running_ = false;
        selectedType_ = "WIRE";

        pinHighlight_ = new PinHighlightItem();
        scene_->addItem(pinHighlight_);

        dragLine_ = nullptr;
        pendingSourceGate_.reset();
        pendingSourceItem_ = nullptr;

        // demo
        setupDemo();
    }

    ~MainWindow() override = default;

private slots:
    void toggleRun() {
        running_ = !running_;
        if (running_) timer_->start(120);
        else timer_->stop();
        runAction_->setText(running_ ? "Pause" : "Run");
    }

    void stepOnce() {
        simulator_->step();
        refreshScene();
    }

    void doClock() {
        simulator_->clock();
        refreshScene();
    }

    void onRunTick() {
        // flip all CLK gates each tick
        for (auto &g : simulator_->gates_) {
            if (g->name() == "CLK") {
                auto clk = std::dynamic_pointer_cast<ClkGate>(g);
                if (clk) {
                    clk->toggle();
                    u64 out = clk->evaluate();
                    clk->setLastOutput(out);
                    if (clk->output_) clk->output_->value = out;
                }
            }
        }
        simulator_->step();
        refreshScene();
    }

private:
    void createToolbar() {
        QToolBar *tb = addToolBar("Controls");
        runAction_ = tb->addAction("Run");
        connect(runAction_, &QAction::triggered, this, &MainWindow::toggleRun);
        QAction *stepAct = tb->addAction("Step");
        connect(stepAct, &QAction::triggered, this, &MainWindow::stepOnce);
        QAction *clkAct = tb->addAction("Clock");
        connect(clkAct, &QAction::triggered, this, &MainWindow::doClock);
        tb->addSeparator();
        QLabel *hint = new QLabel("Right-drag from output to input. Left-click SWITCH/CLK to toggle.");
        tb->addWidget(hint);
    }

    void createPaletteDock() {
        QDockWidget *dock = new QDockWidget("Palette", this);
        QWidget *w = new QWidget(dock);
        QVBoxLayout *lay = new QVBoxLayout(w);
        QStringList types = {"WIRE","NAND","AND","OR","XOR","NOT","REG","SWITCH","LED","CLK","INC"};
        for (const auto &t : types) {
            QPushButton *b = new QPushButton(t, w);
            connect(b, &QPushButton::clicked, this, [this, t](){ selectedType_ = t; });
            lay->addWidget(b);
        }
        w->setLayout(lay);
        dock->setWidget(w);
        addDockWidget(Qt::LeftDockWidgetArea, dock);

        // intercept mouse events on the view's viewport
        view_->viewport()->installEventFilter(this);
    }

    // event filter to handle mouse clicks and drag on the view
    bool eventFilter(QObject *obj, QEvent *ev) override {
        if (obj == view_->viewport()) {
            if (ev->type() == QEvent::MouseButtonPress) {
                auto mev = static_cast<QMouseEvent*>(ev);
                QPointF scenePos = view_->mapToScene(mev->pos());
                if (mev->button() == Qt::LeftButton) {
                    QGraphicsItem *it = scene_->itemAt(scenePos, QTransform());
                    if (auto gi = dynamic_cast<GateItem*>(it)) {
                        auto g = gi->gate();
                        if (g->name() == "SWITCH") {
                            auto sw = std::dynamic_pointer_cast<SwitchGate>(g);
                            if (sw) { sw->toggle(); updateGateOutput(sw); simulator_->step(); refreshScene(); }
                        } else if (g->name() == "CLK") {
                            auto clk = std::dynamic_pointer_cast<ClkGate>(g);
                            if (clk) { clk->toggle(); updateGateOutput(clk); simulator_->step(); refreshScene(); }
                        }
                        return true;
                    } else {
                        placeGateAt(selectedType_, scenePos);
                        return true;
                    }
                } else if (mev->button() == Qt::RightButton) {
                    // start drag from output if clicked near an output pin
                    QGraphicsItem *it = scene_->itemAt(scenePos, QTransform());
                    if (auto gi = dynamic_cast<GateItem*>(it)) {
                        int outHit = hitOutputPin(gi, scenePos);
                        if (outHit >= 0) {
                            // start drag
                            pendingSourceItem_ = gi;
                            pendingSourceGate_ = gi->gate();
                            QPointF start = gi->outputPinScenePos();
                            dragLine_ = new DragLineItem(start);
                            scene_->addItem(dragLine_);
                            // capture mouse moves/releases via eventFilter
                            return true;
                        }
                    }
                }
            } else if (ev->type() == QEvent::MouseMove) {
                auto mev = static_cast<QMouseEvent*>(ev);
                QPointF scenePos = view_->mapToScene(mev->pos());
                if (dragLine_) {
                    dragLine_->setEndPoint(scenePos);
                    // detect hover target pin
                    QGraphicsItem *hit = scene_->itemAt(scenePos, QTransform());
                    if (auto gi = dynamic_cast<GateItem*>(hit)) {
                        int pin = gi->hitInputPin(scenePos);
                        if (pin >= 0) {
                            pinHighlight_->showAt(gi->inputPinScenePos(pin));
                            hoverTargetItem_ = gi;
                            hoverPinIndex_ = pin;
                        } else {
                            pinHighlight_->hideNow();
                            hoverTargetItem_ = nullptr;
                            hoverPinIndex_ = -1;
                        }
                    } else {
                        pinHighlight_->hideNow();
                        hoverTargetItem_ = nullptr;
                        hoverPinIndex_ = -1;
                    }
                    return true;
                }
            } else if (ev->type() == QEvent::MouseButtonRelease) {
                auto mev = static_cast<QMouseEvent*>(ev);
                QPointF scenePos = view_->mapToScene(mev->pos());
                if (mev->button() == Qt::RightButton && dragLine_) {
                    // finish drag
                    if (hoverTargetItem_ && pendingSourceGate_) {
                        QPointF targetPos = hoverTargetItem_->inputPinScenePos(hoverPinIndex_);
                        // animate dragLine to target, then create connection
                        connectAnimationAndCreateConnection(dragLine_, pendingSourceItem_, pendingSourceGate_, hoverTargetItem_, hoverPinIndex_);
                        // clear pending
                        pendingSourceGate_.reset();
                        pendingSourceItem_ = nullptr;
                        hoverTargetItem_ = nullptr;
                        hoverPinIndex_ = -1;
                        pinHighlight_->hideNow();
                    } else {
                        // no valid target: fade out and remove
                        fadeAndRemoveDragLine(dragLine_);
                        pendingSourceGate_.reset();
                        pendingSourceItem_ = nullptr;
                        pinHighlight_->hideNow();
                    }
                    dragLine_ = nullptr;
                    return true;
                }
            }
        }
        return QMainWindow::eventFilter(obj, ev);
    }

    // helper: detect if click near output pin (we only have one output pin)
    int hitOutputPin(GateItem *gi, const QPointF &scenePos) {
        QPointF local = gi->mapFromScene(scenePos);
        QRectF br = gi->boundingRect();
        qreal py = br.center().y();
        QPointF pinPos(br.right()+14, py);
        if (QLineF(local, pinPos).length() <= 12.0) return 0;
        return -1;
    }

    void connectAnimationAndCreateConnection(DragLineItem *line,
                                             GateItem *fromItem,
                                             std::shared_ptr<Gate> fromGate,
                                             GateItem *toItem,
                                             int toPinIndex)
    {
        if (!line || !fromItem || !toItem) return;
        QPointF target = toItem->inputPinScenePos(toPinIndex);
        line->animateTo(target, 220);

        // after animation finishes (approx ms), create connection and remove drag line
        QTimer::singleShot(240, this, [=]() {
            // create persistent connection item
            ConnectionItem *conn = new ConnectionItem(fromItem->outputPinScenePos(), target);
            scene_->addItem(conn);
            // model: connect nodes
            toItem->gate()->inputs_[toPinIndex] = fromGate->output_;
            // ensure both gates are in simulator
            if (!containsGate(fromGate)) simulator_->addGate(fromGate);
            if (!containsGate(toItem->gate())) simulator_->addGate(toItem->gate());
            simulator_->step();
            refreshScene();
            // remove drag line
            if (line->scene()) scene_->removeItem(line);
            delete line;
        });
    }

    void fadeAndRemoveDragLine(DragLineItem *line) {
        if (!line) return;
        QPropertyAnimation *fade = new QPropertyAnimation(line, "opacity");
        fade->setDuration(220);
        fade->setStartValue(1.0);
        fade->setEndValue(0.0);
        fade->setEasingCurve(QEasingCurve::OutCubic);
        connect(fade, &QPropertyAnimation::finished, fade, &QObject::deleteLater);
        connect(fade, &QPropertyAnimation::finished, [=]() {
            if (line->scene()) scene_->removeItem(line);
            delete line;
        });
        fade->start(QAbstractAnimation::DeleteWhenStopped);
    }

    bool containsGate(const std::shared_ptr<Gate>& g) const {
        for (auto &x : simulator_->gates_) if (x == g) return true;
        return false;
    }

    void placeGateAt(const QString &type, const QPointF &pos) {
        std::shared_ptr<Gate> g;
        if (type == "WIRE") g = std::make_shared<WireGate>();
        else if (type == "NAND") g = std::make_shared<NandGate>();
        else if (type == "AND") g = std::make_shared<AndGate>();
        else if (type == "OR") g = std::make_shared<OrGate>();
        else if (type == "XOR") g = std::make_shared<XorGate>();
        else if (type == "NOT") g = std::make_shared<NotGate>();
        else if (type == "REG") g = std::make_shared<RegGate>();
        else if (type == "SWITCH") g = std::make_shared<SwitchGate>();
        else if (type == "LED") g = std::make_shared<LedGate>();
        else if (type == "CLK") g = std::make_shared<ClkGate>();
        else if (type == "INC") g = std::make_shared<IncGate>();
        else g = std::make_shared<WireGate>();

        // initialize output node
        if (g->output_) {
            u64 out = g->evaluate();
            g->setLastOutput(out);
            g->output_->value = out;
        }

        simulator_->addGate(g);
        auto item = new GateItem(g);
        item->setPos(pos);
        scene_->addItem(item);
    }

    void updateGateOutput(const std::shared_ptr<Gate>& g) {
        u64 out = g->evaluate();
        g->setLastOutput(out);
        if (g->output_) g->output_->value = out;
    }

    void refreshScene() {
        for (QGraphicsItem *it : scene_->items()) {
            if (auto gi = dynamic_cast<GateItem*>(it)) {
                auto g = gi->gate();
                if (g->output_) g->setLastOutput(g->output_->value);
                gi->update();
            } else if (auto conn = dynamic_cast<ConnectionItem*>(it)) {
                // update endpoints if connected gates moved (not tracked here)
                // For a full implementation, store pointers to GateItems and update endpoints.
            }
        }
    }

    void setupDemo() {
        // place a small demo: SWITCH -> INC -> REG -> LED
        placeGateAt("SWITCH", QPointF(220,120));
        placeGateAt("INC", QPointF(420,120));
        placeGateAt("REG", QPointF(620,120));
        placeGateAt("LED", QPointF(820,120));

        // collect placed gates (scene items are in reverse insertion order)
        std::vector<std::shared_ptr<Gate>> placed;
        std::vector<GateItem*> items;
        for (QGraphicsItem *it : scene_->items()) {
            if (auto gi = dynamic_cast<GateItem*>(it)) items.push_back(gi);
        }
        // items are in scene order (last added first), so reverse to get placement order
        std::reverse(items.begin(), items.end());
        for (auto gi : items) placed.push_back(gi->gate());
        if (placed.size() >= 4) {
            auto sw = placed[0];
            auto inc = placed[1];
            auto reg = placed[2];
            auto led = placed[3];
            inc->inputs_[0] = sw->output_;
            reg->inputs_[0] = inc->output_;
            led->inputs_[0] = reg->output_;
            simulator_->step();
            refreshScene();
        }
    }

private:
    QGraphicsScene *scene_;
    QGraphicsView *view_;
    std::unique_ptr<Simulator> simulator_;
    QTimer *timer_;
    QAction *runAction_;
    bool running_;
    QString selectedType_;

    // drag/connect state
    DragLineItem *dragLine_;
    std::shared_ptr<Gate> pendingSourceGate_;
    GateItem *pendingSourceItem_;
    PinHighlightItem *pinHighlight_;
    GateItem *hoverTargetItem_;
    int hoverPinIndex_ = -1;
};

/* -------------------------
   main
   ------------------------- */

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    MainWindow w;
    w.resize(1200,820);
    w.show();
    return app.exec();
}

#include "digisim2.moc"
