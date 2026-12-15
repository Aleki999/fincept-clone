#pragma once
// QsChart — stacked time-series panes sharing one time axis (price + overlays
// with trade markers on top, oscillators / equity / drawdown below) with a
// hover crosshair. QsHistogram — a distribution chart (Monte Carlo outcomes).

#include "ui/theme/ChartStyle.h"

#include <QColor>
#include <QString>
#include <QVector>

namespace fincept::screens::quant_studio {

class QsChart : public ui::PaintedChart {
    Q_OBJECT
  public:
    struct Line {
        QString name;
        QVector<double> v; // NaN = no value
        QColor color;
        bool dashed = false;
        bool area = false; // fill to the pane's zero / bottom
    };
    struct Pane {
        QString title;
        double weight = 1.0;
        bool candles = false; // draw the OHLC set with set_ohlc()
        bool percent = false; // values are already percent
        QVector<Line> lines;
        QVector<double> hlines; // reference levels (e.g. RSI 30 / 70)
    };
    struct Marker {
        int index = 0;
        double price = 0;
        bool up = true;
        QString text;
    };

    explicit QsChart(QWidget* parent = nullptr);

    void set_time(const QVector<qint64>& t_ms);
    void set_ohlc(const QVector<double>& o, const QVector<double>& h, const QVector<double>& l,
                  const QVector<double>& c);
    void set_panes(const QVector<Pane>& panes);
    void set_markers(const QVector<Marker>& markers); // drawn on the first pane
    void clear_all();
    int points() const { return int(t_.size()); }

  protected:
    void paint_chart(QPainter& p, const QRectF& r) override;
    void paint_overlay(QPainter& p, const QRectF& r) override;
    bool has_data() const override { return !t_.isEmpty() && !panes_.isEmpty(); }
    void mouseMoveEvent(QMouseEvent* e) override;
    void on_hover_left() override;

  private:
    struct Layout {
        QRectF plot;     // whole plot area (all panes)
        QVector<QRectF> panes;
        QVector<double> lo, hi;
    };
    Layout layout_for(const QRectF& r) const;
    double x_of(int i, const QRectF& plot) const;
    int index_at(double x, const QRectF& plot) const;
    QString time_text(qint64 ms, bool with_time) const;

    QVector<qint64> t_;
    QVector<double> o_, h_, l_, c_;
    QVector<Pane> panes_;
    QVector<Marker> markers_;
    int hover_ = -1;
    Layout last_;
};

class QsHistogram : public ui::PaintedChart {
    Q_OBJECT
  public:
    explicit QsHistogram(QWidget* parent = nullptr);
    /// `edges` has counts.size() + 1 entries. `marks` are labelled vertical lines.
    void set_data(const QVector<double>& counts, const QVector<double>& edges,
                  const QVector<QPair<double, QString>>& marks = {});

  protected:
    void paint_chart(QPainter& p, const QRectF& r) override;
    bool has_data() const override { return !counts_.isEmpty(); }

  private:
    QVector<double> counts_, edges_;
    QVector<QPair<double, QString>> marks_;
};

} // namespace fincept::screens::quant_studio
