// qshader.cpp
// Single-file GLSL editor + viewer for Qt5/Qt6 (QOpenGLWidget).
// Build: QT += widgets core gui opengl
// If using CMake, link Qt Widgets and Qt OpenGL modules.

#include <QApplication>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QLabel>
#include <QTimer>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QOpenGLWidget>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLShader>
#include <QElapsedTimer>
#include <QMouseEvent>
#include <QVector2D>
#include <QVector3D>
#include <QDebug>
#include <QRegularExpression> // <-- use QRegularExpression (Qt6 / modern Qt)

// -----------------------------
// GlWidget: OpenGL renderer
// -----------------------------
class GlWidget : public QOpenGLWidget, protected QOpenGLFunctions {
    Q_OBJECT
public:
    explicit GlWidget(QWidget *parent = nullptr)
        : QOpenGLWidget(parent), program(nullptr) {
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);
        timer.start();
    }

    ~GlWidget() override {
        makeCurrent();
        delete program;
        doneCurrent();
    }

    // Set fragment shader source; returns true if compiled OK. If not, errorText filled.
    bool setFragmentShader(const QString &fragSrc, QString *errorText = nullptr) {
        QString frag = fragSrc;
        if (frag.trimmed().isEmpty()) {
            frag = R"(
#ifdef GL_ES
precision mediump float;
#endif
uniform vec3 iResolution;
uniform float iTime;
uniform vec2 iMouse;
out vec4 fragColor;
void main() {
    vec2 uv = gl_FragCoord.xy / iResolution.xy;
    vec3 col = 0.5 + 0.5*cos(iTime+uv.xyx+vec3(0,2,4));
    fragColor = vec4(col,1.0);
}
)";
        }

        return compileProgram(frag, errorText);
    }

protected:
    void initializeGL() override {
        initializeOpenGLFunctions();
        glClearColor(0, 0, 0, 1);
        // compile default shader
        QString err;
        setFragmentShader(QString(), &err);
    }

    void resizeGL(int w, int h) override {
        glViewport(0, 0, w, h);
    }

    void paintGL() override {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (!program) return;

        program->bind();
        float t = timer.elapsed() / 1000.0f;
        program->setUniformValue("iTime", t);
        program->setUniformValue("iResolution", QVector3D(float(width()), float(height()), 0.0f));
        QVector2D mouseNorm(lastMouse.x() / float(width()), lastMouse.y() / float(height()));
        program->setUniformValue("iMouse", mouseNorm);

        // Full-screen triangle
        static const float verts[] = {
            -1.0f, -1.0f,
             3.0f, -1.0f,
            -1.0f,  3.0f
        };

        GLuint vbo = 0;
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);

        int posLoc = program->attributeLocation("aPos");
        if (posLoc >= 0) {
            program->enableAttributeArray(posLoc);
            program->setAttributeBuffer(posLoc, GL_FLOAT, 0, 2, 0);
        }

        glDrawArrays(GL_TRIANGLES, 0, 3);

        if (posLoc >= 0) program->disableAttributeArray(posLoc);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glDeleteBuffers(1, &vbo);

        program->release();
        update(); // continuous render for iTime animation
    }

    void mouseMoveEvent(QMouseEvent *event) override {
        lastMouse = event->pos();
        update();
    }

private:
    QOpenGLShaderProgram *program;
    QElapsedTimer timer;
    QPoint lastMouse;

    bool compileProgram(const QString &fragSrc, QString *errorText) {
        // Minimal vertex shader
        const char *vertSrc = R"(
#version 330 core
in vec2 aPos;
out vec2 vUV;
void main() {
    vUV = aPos * 0.5 + 0.5;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

        // Prepare fragment header to support both modern 'out' and legacy gl_FragColor usage
        QString frag = fragSrc;
        QString header = "#version 330 core\n"
                         "out vec4 fragColor;\n"
                         "#define gl_FragColor fragColor\n";
        if (!frag.contains("#version")) {
            frag = header + frag;
        } else {
            // Replace the first #version line with itself plus fragColor/out mapping using QRegularExpression
            QRegularExpression re("(^\\s*#version[^\\n]*\\n)");
            frag.replace(re, "\\1out vec4 fragColor;\n#define gl_FragColor fragColor\n");
        }

        makeCurrent();
        QOpenGLShaderProgram *newProg = new QOpenGLShaderProgram();
        bool ok = true;
        QString log;

        if (!newProg->addShaderFromSourceCode(QOpenGLShader::Vertex, vertSrc)) {
            ok = false;
            log = newProg->log();
        }

        if (ok) {
            if (!newProg->addShaderFromSourceCode(QOpenGLShader::Fragment, frag)) {
                ok = false;
                log = newProg->log();
            }
        }

        if (ok) {
            // bind attribute location before linking
            newProg->bindAttributeLocation("aPos", 0);
            if (!newProg->link()) {
                ok = false;
                log = newProg->log();
            }
        }

        if (ok) {
            delete program;
            program = newProg;
            // ensure attribute is enabled (location already bound)
            program->bind();
            program->release();
            update();
            if (errorText) *errorText = QString();
            return true;
        } else {
            if (errorText) *errorText = log;
            delete newProg;
            return false;
        }
    }
};

// -----------------------------
// MainWindow: UI + editor
// -----------------------------
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow(QWidget *parent = nullptr) : QMainWindow(parent) {
        QWidget *central = new QWidget;
        setCentralWidget(central);

        glWidget = new GlWidget(this);
        editor = new QPlainTextEdit(this);
        compileBtn = new QPushButton("Compile", this);
        statusLabel = new QLabel("Ready", this);
        debounceTimer = new QTimer(this);
        debounceTimer->setSingleShot(true);
        debounceTimer->setInterval(400);

        const char *defaultFrag = R"(
#ifdef GL_ES
precision mediump float;
#endif
uniform vec3 iResolution;
uniform float iTime;
uniform vec2 iMouse;
void main() {
    vec2 uv = gl_FragCoord.xy / iResolution.xy;
    vec3 col = 0.5 + 0.5*cos(iTime+uv.xyx+vec3(0,2,4));
    gl_FragColor = vec4(col,1.0);
}
)";
        editor->setPlainText(defaultFrag);

        QVBoxLayout *leftLayout = new QVBoxLayout;
        leftLayout->addWidget(editor);
        leftLayout->addWidget(statusLabel);
        leftLayout->addWidget(compileBtn);

        QHBoxLayout *mainLayout = new QHBoxLayout;
        mainLayout->addLayout(leftLayout, 1);
        mainLayout->addWidget(glWidget, 2);

        central->setLayout(mainLayout);
        resize(1000, 600);

        connect(compileBtn, &QPushButton::clicked, this, &MainWindow::compileShader);
        connect(editor, &QPlainTextEdit::textChanged, this, &MainWindow::editorTextChanged);
        connect(debounceTimer, &QTimer::timeout, this, &MainWindow::compileShader);

        compileShader();
    }

private slots:
    void compileShader() {
        QString src = editor->toPlainText();
        QString errors;
        bool ok = glWidget->setFragmentShader(src, &errors);
        if (!ok) {
            statusLabel->setText("Compile error");
            statusLabel->setToolTip(errors);
        } else {
            statusLabel->setText("Compiled OK");
            statusLabel->setToolTip(QString());
        }
    }

    void editorTextChanged() {
        debounceTimer->start();
    }

private:
    GlWidget *glWidget;
    QPlainTextEdit *editor;
    QPushButton *compileBtn;
    QLabel *statusLabel;
    QTimer *debounceTimer;
};

// -----------------------------
// main()
// -----------------------------
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    MainWindow w;
    w.show();
    return app.exec();
}

#include "qshadertoy.moc"
