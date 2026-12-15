#include "screens/quant_studio/QsCodeEditor.h"

#include "ui/theme/Theme.h"

#include <QKeyEvent>
#include <QPainter>
#include <QTextBlock>

namespace fincept::screens::quant_studio {

// ── highlighter ──────────────────────────────────────────────────────────────

QsPythonHighlighter::QsPythonHighlighter(QTextDocument* doc) : QSyntaxHighlighter(doc) {
    triple_ = QRegularExpression(QStringLiteral("(\"\"\"|''')"));
    refresh_theme();
}

void QsPythonHighlighter::refresh_theme() {
    rules_.clear();
    auto fmt = [](const QColor& c, bool bold = false, bool italic = false) {
        QTextCharFormat f;
        f.setForeground(c);
        if (bold)
            f.setFontWeight(QFont::DemiBold);
        f.setFontItalic(italic);
        return f;
    };
    const QColor kw = ui::colors::AMBER;
    const QColor builtin = ui::colors::CYAN;
    const QColor api = ui::colors::INFO;
    const QColor num = ui::colors::WARNING;
    const QColor dim = ui::colors::TEXT_TERTIARY;
    const QColor deco = ui::colors::POSITIVE;

    static const char* kKeywords[] = {"and", "as", "assert", "async", "await", "break", "class", "continue",
                                      "def", "del", "elif", "else", "except", "finally", "for", "from",
                                      "global", "if", "import", "in", "is", "lambda", "nonlocal", "not",
                                      "or", "pass", "raise", "return", "try", "while", "with", "yield",
                                      "True", "False", "None"};
    for (const char* k : kKeywords)
        rules_.push_back({QRegularExpression(QStringLiteral("\\b%1\\b").arg(QLatin1String(k))), fmt(kw, true)});

    rules_.push_back({QRegularExpression(QStringLiteral(
                          "\\b(len|range|min|max|abs|sum|round|float|int|str|bool|dict|list|tuple|set|print|"
                          "enumerate|zip|isinstance|super|any|all|sorted|map|filter)\\b")),
                      fmt(builtin)});
    // the strategy API: these are what a user reads most
    rules_.push_back({QRegularExpression(QStringLiteral(
                          "\\b(self\\.)?(buy|sell|exit|set_stops|crossed_above|crossed_below|I|log|plot|"
                          "position|equity|cash|init|next|on_fill|on_stop)\\b(?=\\s*\\(|\\b)")),
                      fmt(api, true), 2});
    rules_.push_back({QRegularExpression(QStringLiteral("\\b(Strategy|ta|indicator|crossover|crossunder)\\b")),
                      fmt(api, true)});
    rules_.push_back({QRegularExpression(QStringLiteral("\\bself\\b")), fmt(dim, false, true)});
    rules_.push_back({QRegularExpression(QStringLiteral("\\b[0-9]+(\\.[0-9]+)?([eE][-+]?[0-9]+)?\\b")), fmt(num)});
    rules_.push_back({QRegularExpression(QStringLiteral("^\\s*@[A-Za-z_][A-Za-z0-9_.]*")), fmt(deco)});
    rules_.push_back({QRegularExpression(QStringLiteral("\\b(?:def|class)\\s+([A-Za-z_][A-Za-z0-9_]*)")),
                      fmt(ui::colors::TEXT_PRIMARY, true), 1});

    string_fmt_ = fmt(ui::colors::POSITIVE);
    comment_fmt_ = fmt(dim, false, true);
    rehighlight();
}

void QsPythonHighlighter::highlightBlock(const QString& text) {
    for (const auto& r : rules_) {
        auto it = r.re.globalMatch(text);
        while (it.hasNext()) {
            const auto m = it.next();
            if (m.capturedStart(r.group) >= 0)
                setFormat(int(m.capturedStart(r.group)), int(m.capturedLength(r.group)), r.fmt);
        }
    }

    // strings and comments, scanned left to right so a '#' inside a string is not a comment
    int i = 0;
    const int n = int(text.size());
    int state = previousBlockState(); // 1 = inside """, 2 = inside '''
    if (state > 0) {
        const QString close = state == 1 ? QStringLiteral("\"\"\"") : QStringLiteral("'''");
        const int end = int(text.indexOf(close));
        if (end < 0) {
            setFormat(0, n, string_fmt_);
            setCurrentBlockState(state);
            return;
        }
        setFormat(0, end + 3, string_fmt_);
        i = end + 3;
    }
    setCurrentBlockState(0);
    while (i < n) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('#')) {
            setFormat(i, n - i, comment_fmt_);
            return;
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            const QString triple = QString(3, c);
            if (text.mid(i, 3) == triple) {
                const int end = int(text.indexOf(triple, i + 3));
                if (end < 0) {
                    setFormat(i, n - i, string_fmt_);
                    setCurrentBlockState(c == QLatin1Char('"') ? 1 : 2);
                    return;
                }
                setFormat(i, end + 3 - i, string_fmt_);
                i = end + 3;
                continue;
            }
            int j = i + 1;
            while (j < n && text.at(j) != c) {
                if (text.at(j) == QLatin1Char('\\'))
                    ++j;
                ++j;
            }
            setFormat(i, qMin(j + 1, n) - i, string_fmt_);
            i = j + 1;
            continue;
        }
        ++i;
    }
}

// ── gutter ───────────────────────────────────────────────────────────────────

class QsGutter : public QWidget {
  public:
    explicit QsGutter(QsCodeEditor* ed) : QWidget(ed), ed_(ed) {}
    QSize sizeHint() const override { return {ed_->gutter_width(), 0}; }

  protected:
    void paintEvent(QPaintEvent* e) override { ed_->paint_gutter(e); }

  private:
    QsCodeEditor* ed_;
};

QsCodeEditor::QsCodeEditor(QWidget* parent) : QPlainTextEdit(parent) {
    gutter_ = new QsGutter(this);
    highlighter_ = new QsPythonHighlighter(document());
    setLineWrapMode(QPlainTextEdit::NoWrap);
    setTabChangesFocus(false);
    connect(this, &QPlainTextEdit::blockCountChanged, this, [this] { update_gutter_width(); });
    connect(this, &QPlainTextEdit::updateRequest, this, &QsCodeEditor::update_gutter);
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, &QsCodeEditor::highlight_current_line);
    refresh_theme();
}

void QsCodeEditor::refresh_theme() {
    QFont f = ui::fonts::font(-1);
    f.setStyleHint(QFont::Monospace);
    f.setFixedPitch(true);
    setFont(f);
    setTabStopDistance(fontMetrics().horizontalAdvance(QLatin1Char(' ')) * 4);
    setStyleSheet(QStringLiteral("QPlainTextEdit{background:%1;color:%2;border:none;selection-background-color:%3;}")
                      .arg(ui::colors::BG_BASE(), ui::colors::TEXT_PRIMARY(), ui::colors::AMBER_DIM()));
    highlighter_->refresh_theme();
    update_gutter_width();
    highlight_current_line();
}

int QsCodeEditor::gutter_width() const {
    int digits = 1;
    for (int m = qMax(1, blockCount()); m >= 10; m /= 10)
        ++digits;
    return 14 + fontMetrics().horizontalAdvance(QLatin1Char('9')) * qMax(3, digits);
}

void QsCodeEditor::update_gutter_width() {
    setViewportMargins(gutter_width(), 0, 0, 0);
}

void QsCodeEditor::update_gutter(const QRect& rect, int dy) {
    if (dy)
        gutter_->scroll(0, dy);
    else
        gutter_->update(0, rect.y(), gutter_->width(), rect.height());
    if (rect.contains(viewport()->rect()))
        update_gutter_width();
}

void QsCodeEditor::resizeEvent(QResizeEvent* e) {
    QPlainTextEdit::resizeEvent(e);
    const QRect cr = contentsRect();
    gutter_->setGeometry(QRect(cr.left(), cr.top(), gutter_width(), cr.height()));
}

void QsCodeEditor::paint_gutter(QPaintEvent* e) {
    QPainter p(gutter_);
    p.fillRect(e->rect(), QColor(ui::colors::BG_SURFACE));
    QTextBlock block = firstVisibleBlock();
    int number = block.blockNumber();
    int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top());
    int bottom = top + qRound(blockBoundingRect(block).height());
    const int current = textCursor().blockNumber();
    p.setFont(font());
    while (block.isValid() && top <= e->rect().bottom()) {
        if (block.isVisible() && bottom >= e->rect().top()) {
            const bool is_err = (number + 1) == error_line_;
            if (is_err)
                p.fillRect(QRect(0, top, gutter_->width(), bottom - top), QColor(ui::colors::NEGATIVE_BG));
            p.setPen(is_err ? QColor(ui::colors::NEGATIVE)
                            : (number == current ? QColor(ui::colors::TEXT_PRIMARY) : QColor(ui::colors::TEXT_TERTIARY)));
            p.drawText(0, top, gutter_->width() - 6, fontMetrics().height(), Qt::AlignRight,
                       QString::number(number + 1));
        }
        block = block.next();
        top = bottom;
        bottom = top + qRound(blockBoundingRect(block).height());
        ++number;
    }
}

void QsCodeEditor::highlight_current_line() {
    QList<QTextEdit::ExtraSelection> extra;
    QTextEdit::ExtraSelection sel;
    sel.format.setBackground(QColor(ui::colors::BG_SURFACE));
    sel.format.setProperty(QTextFormat::FullWidthSelection, true);
    sel.cursor = textCursor();
    sel.cursor.clearSelection();
    extra.append(sel);
    if (error_line_ > 0) {
        QTextBlock b = document()->findBlockByNumber(error_line_ - 1);
        if (b.isValid()) {
            QTextEdit::ExtraSelection err;
            err.format.setBackground(QColor(ui::colors::NEGATIVE_BG));
            err.format.setProperty(QTextFormat::FullWidthSelection, true);
            err.cursor = QTextCursor(b);
            extra.append(err);
        }
    }
    setExtraSelections(extra);
    gutter_->update();
}

void QsCodeEditor::set_error_line(int line) {
    error_line_ = line;
    if (line > 0) {
        QTextBlock b = document()->findBlockByNumber(line - 1);
        if (b.isValid()) {
            QTextCursor c(b);
            setTextCursor(c);
            centerCursor();
        }
    }
    highlight_current_line();
}

void QsCodeEditor::keyPressEvent(QKeyEvent* e) {
    if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && (e->modifiers() & Qt::ControlModifier)) {
        emit run_requested();
        return;
    }
    if (e->key() == Qt::Key_Tab && !(e->modifiers() & ~Qt::KeypadModifier)) {
        QTextCursor c = textCursor();
        if (!c.hasSelection()) {
            c.insertText(QStringLiteral("    "));
            return;
        }
        // indent every selected line
        const int start = c.selectionStart(), end = c.selectionEnd();
        c.setPosition(start);
        c.movePosition(QTextCursor::StartOfBlock);
        c.beginEditBlock();
        while (c.position() <= end && !c.atEnd()) {
            c.insertText(QStringLiteral("    "));
            if (!c.movePosition(QTextCursor::NextBlock))
                break;
        }
        c.endEditBlock();
        return;
    }
    if (e->key() == Qt::Key_Backtab) {
        QTextCursor c = textCursor();
        const int start = c.selectionStart(), end = c.selectionEnd();
        c.setPosition(start);
        c.movePosition(QTextCursor::StartOfBlock);
        c.beginEditBlock();
        do {
            const QString line = c.block().text();
            int k = 0;
            while (k < 4 && k < line.size() && line.at(k) == QLatin1Char(' '))
                ++k;
            for (int r = 0; r < k; ++r)
                c.deleteChar();
            if (!c.movePosition(QTextCursor::NextBlock))
                break;
        } while (c.position() <= end);
        c.endEditBlock();
        return;
    }
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
        // keep the indentation; open a block after ':'
        const QString line = textCursor().block().text();
        int indent = 0;
        while (indent < line.size() && line.at(indent) == QLatin1Char(' '))
            ++indent;
        const QString before = line.left(textCursor().positionInBlock()).trimmed();
        if (before.endsWith(QLatin1Char(':')))
            indent += 4;
        QPlainTextEdit::keyPressEvent(e);
        textCursor().insertText(QString(indent, QLatin1Char(' ')));
        return;
    }
    QPlainTextEdit::keyPressEvent(e);
    if (error_line_ > 0 && !e->text().isEmpty()) {
        error_line_ = 0;
        highlight_current_line();
    }
}

} // namespace fincept::screens::quant_studio
