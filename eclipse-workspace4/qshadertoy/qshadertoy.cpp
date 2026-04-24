// glsl_shadertoy_editor.cpp
// Single-file Qt6 application: GLSL editor with syntax highlighting and live OpenGL preview.
// Build with Qt6 (Widgets + OpenGL). C++17.

#include <QtWidgets>
#include <QtGui>
#include <QtOpenGL>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QElapsedTimer>

// ----------------------------- GLSL Syntax Highlighter -----------------------------
class GLSLHighlighter : public QSyntaxHighlighter {
    Q_OBJECT
public:
    GLSLHighlighter(QTextDocument *parent = nullptr) : QSyntaxHighlighter(parent) {
        HighlightingRule rule;

        // Keywords
        QStringList keywordPatterns = {
            "\\bvoid\\b","\\bint\\b","\\bfloat\\b","\\bdouble\\b","\\bvec2\\b","\\bvec3\\b","\\bvec4\\b",
            "\\bmat2\\b","\\bmat3\\b","\\bmat4\\b","\\bif\\b","\\belse\\b","\\bfor\\b","\\bwhile\\b","\\breturn\\b",
            "\\buniform\\b","\\battribute\\b","\\bvarying\\b","\\bin\\b","\\bout\\b","\\bconst\\b","\\bbreak\\b",
            "\\bcontinue\\b","\\bdiscard\\b","\\bprecision\\b","\\bhighp\\b","\\blowp\\b","\\bmediump\\b","\\bstruct\\b"
        };
        QTextCharFormat keywordFormat;
        keywordFormat.setForeground(Qt::darkBlue);
        keywordFormat.setFontWeight(QFont::Bold);
        for (const QString &pattern : keywordPatterns) {
            rule.pattern = QRegularExpression(pattern);
            rule.format = keywordFormat;
            highlightingRules.append(rule);
        }

        // Builtins / functions
        QStringList builtinPatterns = {
            "\\btexture\\b","\\btexture2D\\b","\\btexture3D\\b","\\btextureCube\\b","\\bmix\\b","\\bclamp\\b",
            "\\bnormalize\\b","\\blength\\b","\\bdot\\b","\\bcross\\b","\\bfract\\b","\\bsin\\b","\\bcos\\b","\\btan\\b",
            "\\bpow\\b","\\bexp\\b","\\blog\\b","\\bmod\\b","\\bmin\\b","\\bmax\\b","\\babs\\b","\\bsmoothstep\\b"
        };
        QTextCharFormat builtinFormat;
        builtinFormat.setForeground(QColor(127, 0, 85));
        for (const QString &pattern : builtinPatterns) {
            rule.pattern = QRegularExpression(pattern);
            rule.format = builtinFormat;
            highlightingRules.append(rule);
        }

        // Numbers
        QTextCharFormat numberFormat;
        numberFormat.setForeground(Qt::darkMagenta);
        rule.pattern = QRegularExpression("\\b[0-9]+(\\.[0-9]+)?\\b");
        rule.format = numberFormat;
        highlightingRules.append(rule);

        // Single-line comments
        QTextCharFormat singleLineCommentFormat;
        singleLineCommentFormat.setForeground(Qt::darkGreen);
        rule.pattern = QRegularExpression("//[^\n]*");
        rule.format = singleLineCommentFormat;
        highlightingRules.append(rule);

        // Multi-line comments
        multiLineCommentFormat.setForeground(Qt::darkGreen);

        commentStartExpression = QRegularExpression("/\\*");
        commentEndExpression = QRegularExpression("\\*/");

        // Preprocessor
        QTextCharFormat preprocFormat;
        preprocFormat.setForeground(Qt::darkRed);
        preprocFormat.setFontWeight(QFont::Bold);
        rule.pattern = QRegularExpression("^\\s*#.*");
        rule.format = preprocFormat;
        highlightingRules.append(rule);
    }

protected:
    void highlightBlock(const QString &text) override {
        for (const HighlightingRule &rule : qAsConst(highlightingRules)) {
            QRegularExpressionMatchIterator i = rule.pattern.globalMatch(text);
            while (i.hasNext()) {
                QRegularExpressionMatch match = i.next();
                setFormat(match.capturedStart(), match.capturedLength(), rule.format);
            }
        }
        setCurrentBlockState(0);

        int startIndex = 0;
        if (previousBlockState() != 1)
            startIndex = text.indexOf(commentStartExpression);

        while (startIndex >= 0) {
            QRegularExpressionMatch endMatch;
            int endIndex = text.indexOf(commentEndExpression, startIndex, &endMatch);
            int commentLength;
            if (endIndex == -1) {
                setCurrentBlockState(1);
                commentLength = text.length() - startIndex;
            } else {
                commentLength = endIndex - startIndex + endMatch.capturedLength();
            }
            setFormat(startIndex, commentLength, multiLineCommentFormat);
            startIndex = text.indexOf(commentStartExpression, startIndex + commentLength);
        }
    }

private:
    struct HighlightingRule { QRegularExpression pattern; QTextCharFormat format; };
    QVector<HighlightingRule> highlightingRules;
    QRegularExpression commentStartExpression;
    QRegularExpression commentEndExpression;
    QTextCharFormat multiLineCommentFormat;
};

// ----------------------------- Line Number Area -----------------------------
class CodeEditor;
class LineNumberArea : public QWidget {
public:
    LineNumberArea(CodeEditor *editor) : QWidget(editor), codeEditor(editor) {}
    QSize sizeHint() const override { return QSize(codeEditor->lineNumberAreaWidth(), 0); }
protected:
    void paintEvent(QPaintEvent *event) override;
private:
    CodeEditor *codeEditor;
};

// ----------------------------- Code Editor with line numbers -----------------------------
class CodeEditor : public QPlainTextEdit {
    Q_OBJECT
public:
    CodeEditor(QWidget *parent = nullptr) : QPlainTextEdit(parent) {
        lineNumberArea = new LineNumberArea(this);
        connect(this, &CodeEditor::blockCountChanged, this, &CodeEditor::updateLineNumberAreaWidth);
        connect(this, &CodeEditor::updateRequest, this, &CodeEditor::updateLineNumberArea);
        connect(this, &CodeEditor::cursorPositionChanged, this, &CodeEditor::highlightCurrentLine);
        updateLineNumberAreaWidth(0);
        highlightCurrentLine();
    }

    int lineNumberAreaWidth() {
        int digits = 1;
        int max = qMax(1, blockCount());
        while (max >= 10) { max /= 10; ++digits; }
        int space = 3 + fontMetrics().horizontalAdvance(QLatin1Char('9')) * digits;
        return space;
    }

    void updateLineNumberAreaWidth(int) {
        setViewportMargins(lineNumberAreaWidth(), 0, 0, 0);
    }

    void updateLineNumberArea(const QRect &rect, int dy) {
        if (dy)
            lineNumberArea->scroll(0, dy);
        else
            lineNumberArea->update(0, rect.y(), lineNumberArea->width(), rect.height());

        if (rect.contains(viewport()->rect()))
            updateLineNumberAreaWidth(0);
    }

    void highlightCurrentLine() {
        QList<QTextEdit::ExtraSelection> extraSelections;
        if (!isReadOnly()) {
            QTextEdit::ExtraSelection selection;
            QColor lineColor = QColor(Qt::yellow).lighter(160);
            selection.format.setBackground(lineColor);
            selection.format.setProperty(QTextFormat::FullWidthSelection, true);
            selection.cursor = textCursor();
            selection.cursor.clearSelection();
            extraSelections.append(selection);
        }
        setExtraSelections(extraSelections);
    }

    void lineNumberAreaPaintEvent(QPaintEvent *event) {
        QPainter painter(lineNumberArea);
        painter.fillRect(event->rect(), Qt::lightGray);

        QTextBlock block = firstVisibleBlock();
        int blockNumber = block.blockNumber();
        int top = (int) blockBoundingGeometry(block).translated(contentOffset()).top();
        int bottom = top + (int) blockBoundingRect(block).height();

        while (block.isValid() && top <= event->rect().bottom()) {
            if (block.isVisible() && bottom >= event->rect().top()) {
                QString number = QString::number(blockNumber + 1);
                painter.setPen(Qt::black);
                painter.drawText(0, top, lineNumberArea->width()-4, fontMetrics().height(),
                                 Qt::AlignRight, number);
            }
            block = block.next();
            top = bottom;
            bottom = top + (int) blockBoundingRect(block).height();
            ++blockNumber;
        }
    }

protected:
    void resizeEvent(QResizeEvent *e) override {
        QPlainTextEdit::resizeEvent(e);
        QRect cr = contentsRect();
        lineNumberArea->setGeometry(QRect(cr.left(), cr.top(), lineNumberAreaWidth(), cr.height()));
    }

private:
    QWidget *lineNumberArea;
    friend class LineNumberArea;
};

void LineNumberArea::paintEvent(QPaintEvent *event) { codeEditor->lineNumberAreaPaintEvent(event); }

// ----------------------------- OpenGL Preview Widget -----------------------------
class GLPreview : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core {
    Q_OBJECT
public:
    GLPreview(QWidget *parent = nullptr)
        : QOpenGLWidget(parent), program(nullptr), timeUniform(-1), resUniform(-1), mouseUniform(-1), channelUniform(-1) {
        setMinimumSize(400, 300);
        startTimer(16); // ~60fps
        elapsed.start();
        mousePos = QPointF(0,0);
        mouseDown = false;
    }

    ~GLPreview() override {
        makeCurrent();
        delete program;
        doneCurrent();
    }

    void setFragmentSource(const QString &src) {
        fragmentSource = src;
        needsCompile = true;
        update();
    }

    QString lastLog() const { return compileLog; }

protected:
    void initializeGL() override {
        initializeOpenGLFunctions();
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);

        // Simple fullscreen triangle (no vertex attributes needed)
        static const GLfloat verts[] = {
            -1.0f, -1.0f,
             3.0f, -1.0f,
            -1.0f,  3.0f
        };
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);

        // Default white texture for iChannel0
        glGenTextures(1, &defaultTex);
        glBindTexture(GL_TEXTURE_2D, defaultTex);
        unsigned char white[4] = {255,255,255,255};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1,1,0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

        // Vertex shader (pass-through)
        vertexSource =
            "#version 330 core\n"
            "layout(location = 0) in vec2 pos;\n"
            "out vec2 vUV;\n"
            "void main(){ vUV = (pos+1.0)*0.5; gl_Position = vec4(pos,0.0,1.0); }\n";

        // initial compile
        compileAndLink();
    }

    void resizeGL(int w, int h) override {
        glViewport(0,0,w,h);
    }

    void paintGL() override {
        if (needsCompile) {
            compileAndLink();
            needsCompile = false;
        }

        glClearColor(0.2f,0.2f,0.2f,1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        if (!program || !program->isLinked()) return;

        program->bind();

        // uniforms
        float t = elapsed.elapsed() / 1000.0f;
        if (timeUniform >= 0) program->setUniformValue(timeUniform, t);
        if (resUniform >= 0) program->setUniformValue(resUniform, QVector3D(width(), height(), 0.0f));
        if (mouseUniform >= 0) program->setUniformValue(mouseUniform, QVector4D(mousePos.x(), mousePos.y(), mouseDown?1.0f:0.0f, 0.0f));
        if (channelUniform >= 0) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, defaultTex);
            program->setUniformValue(channelUniform, 0);
        }

        // draw fullscreen triangle
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        GLint posLoc = 0;
        glEnableVertexAttribArray(posLoc);
        glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, (void*)0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisableVertexAttribArray(posLoc);

        program->release();
    }

    void timerEvent(QTimerEvent *) override { update(); }

    void mousePressEvent(QMouseEvent *e) override {
        mouseDown = true;
        mousePos = e->localPos();
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        mouseDown = false;
        mousePos = e->localPos();
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        mousePos = e->localPos();
    }

private:
    QString fragmentSource;
    QString vertexSource;
    QOpenGLShaderProgram *program;
    bool needsCompile = false;
    QString compileLog;
    QElapsedTimer elapsed;
    GLuint vao=0, vbo=0, defaultTex=0;
    int timeUniform, resUniform, mouseUniform, channelUniform;
    QPointF mousePos;
    bool mouseDown;

    void compileAndLink() {
        makeCurrent();
        delete program;
        program = new QOpenGLShaderProgram();

        bool ok = true;
        QString log;

        // Vertex
        if (!program->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource)) {
            log += "Vertex shader compile error:\n" + program->log() + "\n";
            ok = false;
        }

        // Build fragment shader wrapper if needed
        QString frag = fragmentSource;
        if (frag.trimmed().isEmpty()) {
            frag = defaultFragment();
        } else {
            frag = adaptShadertoyFragment(frag);
        }

        if (!program->addShaderFromSourceCode(QOpenGLShader::Fragment, frag)) {
            log += "Fragment shader compile error:\n" + program->log() + "\n";
            ok = false;
        }

        if (ok) {
            if (!program->link()) {
                log += "Link error:\n" + program->log() + "\n";
                ok = false;
            }
        }

        compileLog = log.isEmpty() ? QString("OK") : log;
        timeUniform = resUniform = mouseUniform = channelUniform = -1;

        if (ok) {
            program->bind();
            timeUniform = program->uniformLocation("iTime");
            resUniform = program->uniformLocation("iResolution");
            mouseUniform = program->uniformLocation("iMouse");
            channelUniform = program->uniformLocation("iChannel0");
            program->release();
        } else {
            // keep program but it may be invalid
        }
        doneCurrent();
        update();
    }

    QString defaultFragment() const {
        return QString(
            "#version 330 core\n"
            "out vec4 fragColor;\n"
            "uniform vec3 iResolution;\n"
            "uniform float iTime;\n"
            "void main(){ vec2 uv = gl_FragCoord.xy / iResolution.xy; fragColor = vec4(uv, 0.5+0.5*sin(iTime),1.0); }\n"
        );
    }

    // Detect Shadertoy-style mainImage and wrap it into a fragment shader main()
    QString adaptShadertoyFragment(const QString &src) {
        QString s = src;
        // If the shader already has a version directive, keep it; otherwise add one.
        QString version = "#version 330 core\n";
        QString body = s;
        if (s.contains("#version")) {
            // leave as-is
            body = s;
            version = "";
        }

        // If it already defines main(), assume it's a full fragment shader
        if (s.contains(QRegularExpression("\\bvoid\\s+main\\s*\\("))) {
            // ensure out variable name is fragColor or gl_FragColor compatibility
            // We'll try to use as-is.
            return version + body;
        }

        // If it contains mainImage(out vec4, in vec2) or mainImage(vec4, vec2)
        bool hasMainImage = s.contains(QRegularExpression("\\bvoid\\s+mainImage\\s*\\s*\\("));
        if (hasMainImage) {
            // Build wrapper that provides Shadertoy uniforms and calls mainImage
            QString wrapper;
            wrapper += version;
            wrapper += "out vec4 fragColor;\n";
            wrapper += "uniform vec3 iResolution;\n";
            wrapper += "uniform float iTime;\n";
            wrapper += "uniform vec4 iMouse;\n";
            wrapper += "uniform sampler2D iChannel0;\n";
            wrapper += "\n";
            wrapper += body;
            wrapper += "\nvoid main(){\n";
            wrapper += "    vec4 col = vec4(0.0);\n";
            wrapper += "    vec2 fragCoord = gl_FragCoord.xy;\n";
            wrapper += "    mainImage(col, fragCoord);\n";
            wrapper += "    fragColor = col;\n";
            wrapper += "}\n";
            return wrapper;
        }

        // If it contains mainImageImage or other variants, fallback to trying to compile as-is with uniforms
        // Otherwise, assume the user pasted a fragment body; wrap into a main that calls user code as a function named userMain()
        // We'll attempt a safe wrapper:
        QString fallback;
        fallback += version;
        fallback += "out vec4 fragColor;\n";
        fallback += "uniform vec3 iResolution;\n";
        fallback += "uniform float iTime;\n";
        fallback += "uniform vec4 iMouse;\n";
        fallback += "uniform sampler2D iChannel0;\n";
        fallback += "\n";
        fallback += body;
        fallback += "\nvoid main(){\n";
        fallback += "    // If your code expects mainImage, define it. Otherwise, try to use gl_FragCoord.\n";
        fallback += "    vec2 uv = gl_FragCoord.xy / iResolution.xy;\n";
        fallback += "    vec4 col = vec4(0.0);\n";
        fallback += "    // If user provided a function named mainImage, call it; otherwise try to use user-defined color variable 'color' or 'fragColor'.\n";
        fallback += "    #ifdef HAS_MAINIMAGE\n";
        fallback += "    mainImage(col, gl_FragCoord.xy);\n";
        fallback += "    #else\n";
        fallback += "    // Try to evaluate a common pattern\n";
        fallback += "    col = vec4(uv, 0.5+0.5*sin(iTime), 1.0);\n";
        fallback += "    #endif\n";
        fallback += "    fragColor = col;\n";
        fallback += "}\n";
        return fallback;
    }
};

// ----------------------------- Main Window -----------------------------
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow() {
        setWindowTitle("GLSL Editor + Shadertoy Preview (single-file)");

        // Editor
        editor = new CodeEditor;
        editor->setPlainText(defaultShaderText());
        editor->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        highlighter = new GLSLHighlighter(editor->document());

        // Preview
        preview = new GLPreview;

        // Buttons
        QPushButton *runBtn = new QPushButton("Run");
        QPushButton *reloadBtn = new QPushButton("Reload");
        QPushButton *pasteBtn = new QPushButton("Paste (Shadertoy)");
        QPushButton *clearBtn = new QPushButton("Clear");

        connect(runBtn, &QPushButton::clicked, this, &MainWindow::onRun);
        connect(reloadBtn, &QPushButton::clicked, this, &MainWindow::onReload);
        connect(pasteBtn, &QPushButton::clicked, this, &MainWindow::onPaste);
        connect(clearBtn, &QPushButton::clicked, this, &MainWindow::onClear);

        // Compile log
        logView = new QTextEdit;
        logView->setReadOnly(true);
        logView->setMaximumHeight(120);

        // Layout
        QWidget *central = new QWidget;
        QHBoxLayout *hl = new QHBoxLayout;
        QVBoxLayout *left = new QVBoxLayout;
        QHBoxLayout *controls = new QHBoxLayout;
        controls->addWidget(runBtn);
        controls->addWidget(reloadBtn);
        controls->addWidget(pasteBtn);
        controls->addWidget(clearBtn);
        controls->addStretch();

        left->addLayout(controls);
        left->addWidget(editor);
        left->addWidget(new QLabel("Compile / Runtime Log:"));
        left->addWidget(logView);

        hl->addLayout(left, 1);
        hl->addWidget(preview, 1);

        central->setLayout(hl);
        setCentralWidget(central);

        // initial compile
        preview->setFragmentSource(editor->toPlainText());
        logView->setPlainText(preview->lastLog());

        // update log periodically
        QTimer *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, &MainWindow::updateLog);
        t->start(500);
    }

private slots:
    void onRun() {
        preview->setFragmentSource(editor->toPlainText());
        updateLog();
    }
    void onReload() {
        preview->setFragmentSource(editor->toPlainText());
        updateLog();
    }
    void onPaste() {
        // Paste from clipboard and try to adapt Shadertoy code
        const QClipboard *clipboard = QGuiApplication::clipboard();
        QString text = clipboard->text();
        if (text.isEmpty()) {
            QMessageBox::information(this, "Paste", "Clipboard is empty or contains no text.");
            return;
        }
        // If the pasted text contains "shadertoy" style mainImage, insert as-is
        editor->insertPlainText(text);
        preview->setFragmentSource(editor->toPlainText());
        updateLog();
    }
    void onClear() {
        editor->clear();
    }
    void updateLog() {
        QString l = preview->lastLog();
        if (l != lastLog) {
            logView->setPlainText(l);
            lastLog = l;
        }
    }

private:
    CodeEditor *editor;
    GLSLHighlighter *highlighter;
    GLPreview *preview;
    QTextEdit *logView;
    QString lastLog;

    QString defaultShaderText() const {
        return QString(
            "// Paste a fragment shader here. For Shadertoy shaders that define\n"
            "// void mainImage(out vec4 fragColor, in vec2 fragCoord)\n"
            "// this app will wrap it and provide uniforms: iTime, iResolution, iMouse, iChannel0.\n\n"
            "// Example minimal shader:\n"
            "void mainImage(out vec4 fragColor, in vec2 fragCoord) {\n"
            "    vec2 uv = fragCoord / iResolution.xy;\n"
            "    vec3 col = 0.5 + 0.5*cos(iTime + uv.xyx + vec3(0,2,4));\n"
            "    fragColor = vec4(col,1.0);\n"
            "}\n"
        );
    }
};

// ----------------------------- main -----------------------------
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("GLSL Editor Shadertoy Preview");
    MainWindow w;
    w.resize(1200, 800);
    w.show();
    return app.exec();
}

#include "qshadertoy.moc"
