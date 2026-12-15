#pragma once
// QsCodeEditor — the Quant Studio source editor: line numbers, Python
// highlighting (with the strategy API names emphasised), auto-indent, Tab as
// four spaces and an error-line marker.

#include <QPlainTextEdit>
#include <QSyntaxHighlighter>
#include <QTextCharFormat>
#include <QVector>
#include <QRegularExpression>

namespace fincept::screens::quant_studio {

class QsPythonHighlighter : public QSyntaxHighlighter {
    Q_OBJECT
  public:
    explicit QsPythonHighlighter(QTextDocument* doc);
    void refresh_theme();

  protected:
    void highlightBlock(const QString& text) override;

  private:
    struct Rule {
        QRegularExpression re;
        QTextCharFormat fmt;
        int group = 0;
    };
    QVector<Rule> rules_;
    QTextCharFormat string_fmt_;
    QTextCharFormat comment_fmt_;
    QRegularExpression triple_;
};

class QsCodeEditor : public QPlainTextEdit {
    Q_OBJECT
  public:
    explicit QsCodeEditor(QWidget* parent = nullptr);

    int gutter_width() const;
    /// Mark a 1-based line as the error location (0 clears it) and scroll to it.
    void set_error_line(int line);
    void refresh_theme();

  signals:
    /// Ctrl+Enter / Cmd+Enter.
    void run_requested();

  protected:
    void resizeEvent(QResizeEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;

  private:
    friend class QsGutter;
    void paint_gutter(QPaintEvent* e);
    void update_gutter_width();
    void update_gutter(const QRect& rect, int dy);
    void highlight_current_line();

    QWidget* gutter_ = nullptr;
    QsPythonHighlighter* highlighter_ = nullptr;
    int error_line_ = 0;
};

} // namespace fincept::screens::quant_studio
