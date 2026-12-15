#include "screens/quant_studio/QsChart.h"

#include "ui/theme/Theme.h"

#include <QDateTime>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include <cmath>
#include <limits>

namespace fincept::screens::quant_studio {

namespace cs = ui::chart_style;

namespace {

constexpr double kLeftAxis = 64.0;
constexpr double kBottomAxis = 20.0;
constexpr double kPaneGap = 8.0;
constexpr double kTitleH = 14.0;

bool finite(double v) {
    return std::isfinite(v);
}

} // namespace

QsChart::QsChart(QWidget* parent) : ui::PaintedChart(parent) {
    setMouseTracking(true);
    setMinimumHeight(180);
    setContentsMargins(4, 4, 8, 2);
}

void QsChart::set_time(const QVector<qint64>& t_ms) {
    t_ = t_ms;
    hover_ = -1;
    invalidate();
}

void QsChart::set_ohlc(const QVector<double>& o, const QVector<double>& h, const QVector<double>& l,
                       const QVector<double>& c) {
    o_ = o;
    h_ = h;
    l_ = l;
    c_ = c;
    invalidate();
}

void QsChart::set_panes(const QVector<Pane>& panes) {
    panes_ = panes;
    invalidate();
}

void QsChart::set_markers(const QVector<Marker>& markers) {
    markers_ = markers;
    invalidate();
}

void QsChart::clear_all() {
    t_.clear();
    o_.clear();
    h_.clear();
    l_.clear();
    c_.clear();
    panes_.clear();
    markers_.clear();
    hover_ = -1;
    invalidate();
}

double QsChart::x_of(int i, const QRectF& plot) const {
    const int n = int(t_.size());
    if (n <= 1)
        return plot.center().x();
    return plot.left() + plot.width() * (double(i) + 0.5) / double(n);
}

int QsChart::index_at(double x, const QRectF& plot) const {
    const int n = int(t_.size());
    if (n == 0 || plot.width() <= 0)
        return -1;
    const int i = int(std::floor((x - plot.left()) / plot.width() * n));
    return qBound(0, i, n - 1);
}

QString QsChart::time_text(qint64 ms, bool with_time) const {
    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(ms).toUTC();
    return with_time ? dt.toString(QStringLiteral("yyyy-MM-dd HH:mm")) : dt.toString(QStringLiteral("yyyy-MM-dd"));
}

QsChart::Layout QsChart::layout_for(const QRectF& r) const {
    Layout L;
    L.plot = QRectF(r.left() + kLeftAxis, r.top(), r.width() - kLeftAxis, r.height() - kBottomAxis);
    double total_w = 0;
    for (const auto& p : panes_)
        total_w += p.weight;
    const double usable = L.plot.height() - kPaneGap * (panes_.size() - 1);
    double y = L.plot.top();
    const int n = int(t_.size());
    for (const auto& pane : panes_) {
        const double h = usable * pane.weight / (total_w > 0 ? total_w : 1);
        L.panes.push_back(QRectF(L.plot.left(), y + kTitleH, L.plot.width(), h - kTitleH));
        y += h + kPaneGap;
        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
        auto take = [&](double v) {
            if (finite(v)) {
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        };
        if (pane.candles) {
            for (int i = 0; i < n && i < l_.size() && i < h_.size(); ++i) {
                take(l_[i]);
                take(h_[i]);
            }
        }
        for (const auto& line : pane.lines)
            for (double v : line.v)
                take(v);
        for (double v : pane.hlines)
            take(v);
        for (const auto& ln : pane.lines)
            if (ln.area)
                take(0.0);
        if (!finite(lo)) {
            lo = 0;
            hi = 1;
        }
        if (hi - lo < 1e-12) {
            const double pad = std::abs(hi) * 0.01 + 1e-6;
            lo -= pad;
            hi += pad;
        }
        const double pad = (hi - lo) * 0.04;
        L.lo.push_back(lo - pad);
        L.hi.push_back(hi + pad);
    }
    return L;
}

void QsChart::paint_chart(QPainter& p, const QRectF& r) {
    p.setRenderHint(QPainter::Antialiasing, true);
    last_ = layout_for(r);
    const int n = int(t_.size());
    const auto fmt = [this](double v) { return format_value(v); };

    for (int k = 0; k < panes_.size(); ++k) {
        const Pane& pane = panes_[k];
        const QRectF pr = last_.panes[k];
        double lo = last_.lo[k], hi = last_.hi[k];
        const QVector<double> ticks = cs::nice_ticks(lo, hi, pr.height() > 120 ? 5 : 3);
        auto pct_fmt = [](double v) { return cs::percent_text(v, 1, false); };
        cs::draw_value_axis(p, pr, ticks, lo, hi, Qt::Vertical,
                            pane.percent ? std::function<QString(double)>(pct_fmt) : std::function<QString(double)>(fmt));
        auto y_of = [&](double v) { return pr.bottom() - (v - lo) / (hi - lo) * pr.height(); };

        // title + legend
        p.setFont(cs::font(-3, QFont::DemiBold));
        double lx = pr.left();
        p.setPen(cs::label_color());
        if (!pane.title.isEmpty()) {
            p.drawText(QPointF(lx, pr.top() - 3), pane.title);
            lx += p.fontMetrics().horizontalAdvance(pane.title) + 12;
        }
        p.setFont(cs::font(-3));
        for (const auto& line : pane.lines) {
            lx += cs::draw_swatch_label(p, QPointF(lx, pr.top() - kTitleH + 1), line.color, line.name,
                                        cs::muted_color()) + 10;
            if (lx > pr.right() - 40)
                break;
        }

        p.save();
        p.setClipRect(pr.adjusted(-1, -1, 1, 1));
        for (double hv : pane.hlines) {
            QPen pen(cs::axis_color(), 1, Qt::DashLine);
            p.setPen(pen);
            p.drawLine(QPointF(pr.left(), y_of(hv)), QPointF(pr.right(), y_of(hv)));
        }

        if (pane.candles && n > 0 && c_.size() >= n) {
            const double w = pr.width() / n;
            const QColor up = ui::colors::POSITIVE, dn = ui::colors::NEGATIVE;
            if (w >= 2.5) {
                for (int i = 0; i < n; ++i) {
                    if (!finite(o_[i]) || !finite(c_[i]))
                        continue;
                    const double x = x_of(i, pr);
                    const bool rising = c_[i] >= o_[i];
                    const QColor col = rising ? up : dn;
                    p.setPen(QPen(col, 1));
                    p.drawLine(QPointF(x, y_of(h_[i])), QPointF(x, y_of(l_[i])));
                    const double bw = std::max(1.0, w * 0.65);
                    QRectF body(x - bw / 2, y_of(std::max(o_[i], c_[i])), bw,
                                std::max(1.0, std::abs(y_of(o_[i]) - y_of(c_[i]))));
                    p.fillRect(body, col);
                }
            } else {
                QPainterPath path;
                bool started = false;
                for (int i = 0; i < n; ++i) {
                    if (!finite(c_[i])) {
                        started = false;
                        continue;
                    }
                    const QPointF pt(x_of(i, pr), y_of(c_[i]));
                    started ? path.lineTo(pt) : path.moveTo(pt);
                    started = true;
                }
                p.setPen(QPen(cs::label_color(), 1.2));
                p.drawPath(path);
            }
        }

        for (const auto& line : pane.lines) {
            QPainterPath path;
            bool started = false;
            int first = -1, last = -1;
            for (int i = 0; i < n && i < line.v.size(); ++i) {
                const double v = line.v[i];
                if (!finite(v)) {
                    started = false;
                    continue;
                }
                const QPointF pt(x_of(i, pr), y_of(v));
                started ? path.lineTo(pt) : path.moveTo(pt);
                if (first < 0)
                    first = i;
                last = i;
                started = true;
            }
            if (line.area && first >= 0) {
                QPainterPath fill = path;
                const double base = y_of(std::clamp(0.0, lo, hi));
                fill.lineTo(QPointF(x_of(last, pr), base));
                fill.lineTo(QPointF(x_of(first, pr), base));
                fill.closeSubpath();
                QColor fc = line.color;
                fc.setAlphaF(0.18);
                p.fillPath(fill, fc);
            }
            QPen pen(line.color, 1.4);
            if (line.dashed)
                pen.setStyle(Qt::DashLine);
            p.setPen(pen);
            p.drawPath(path);
        }

        if (k == 0) {
            for (const auto& m : markers_) {
                if (m.index < 0 || m.index >= n)
                    continue;
                const double x = x_of(m.index, pr);
                const double y = y_of(m.price);
                const double s = 5;
                QPainterPath tri;
                if (m.up) {
                    tri.moveTo(x, y + 3);
                    tri.lineTo(x - s, y + 3 + s * 1.6);
                    tri.lineTo(x + s, y + 3 + s * 1.6);
                } else {
                    tri.moveTo(x, y - 3);
                    tri.lineTo(x - s, y - 3 - s * 1.6);
                    tri.lineTo(x + s, y - 3 - s * 1.6);
                }
                tri.closeSubpath();
                p.fillPath(tri, m.up ? QColor(ui::colors::POSITIVE) : QColor(ui::colors::NEGATIVE));
            }
        }
        p.restore();
    }

    // time axis under the last pane: labels every `step` bars, never closer than their own width
    if (n > 0 && !last_.panes.isEmpty()) {
        const QRectF lastp = last_.panes.back();
        const bool intraday = n > 1 && (t_[1] - t_[0]) < 86400000LL;
        const bool one_day = intraday && QDateTime::fromMSecsSinceEpoch(t_.front()).toUTC().date() ==
                                             QDateTime::fromMSecsSinceEpoch(t_.back()).toUTC().date();
        auto label = [&](int i) {
            return one_day ? QDateTime::fromMSecsSinceEpoch(t_[i]).toUTC().toString(QStringLiteral("HH:mm"))
                           : time_text(t_[i], intraday);
        };
        p.setFont(cs::axis_font());
        p.setPen(cs::axis_text_color());
        const double label_w = p.fontMetrics().horizontalAdvance(label(0)) + 28;
        const double bar_w = lastp.width() / n;
        const int step = std::max(1, int(std::ceil(label_w / std::max(bar_w, 1e-6))));
        double prev_right = -1e18;
        for (int i = 0; i < n; i += step) {
            const double x = x_of(i, lastp);
            const QString s = label(i);
            const double w = p.fontMetrics().horizontalAdvance(s);
            const double xl = std::clamp(x - w / 2, lastp.left(), lastp.right() - w);
            if (xl < prev_right + 12)
                continue; // edge clamping pushed it into its neighbour
            p.drawText(QPointF(xl, lastp.bottom() + 14), s);
            prev_right = xl + w;
        }
    }
}

void QsChart::paint_overlay(QPainter& p, const QRectF& r) {
    Q_UNUSED(r);
    if (hover_ < 0 || hover_ >= t_.size() || last_.panes.isEmpty())
        return;
    const double x = x_of(hover_, last_.panes.front());
    p.setPen(QPen(cs::highlight_color(), 1, Qt::DotLine));
    p.drawLine(QPointF(x, last_.plot.top()), QPointF(x, last_.panes.back().bottom()));
}

void QsChart::mouseMoveEvent(QMouseEvent* e) {
    if (!chart_visible() || last_.panes.isEmpty()) {
        ui::PaintedChart::mouseMoveEvent(e);
        return;
    }
    const QPointF pos = e->position();
    if (pos.x() < last_.plot.left() || pos.x() > last_.plot.right()) {
        hover_ = -1;
        hide_tip();
        update();
        return;
    }
    hover_ = index_at(pos.x(), last_.plot);
    const bool intraday = t_.size() > 1 && (t_[1] - t_[0]) < 86400000LL;
    QVector<QPair<QString, QString>> rows;
    if (hover_ < c_.size() && hover_ < o_.size()) {
        rows.push_back({tr("O / H / L / C"), QStringLiteral("%1 / %2 / %3 / %4")
                                                  .arg(format_value(o_[hover_]), format_value(h_[hover_]),
                                                       format_value(l_[hover_]), format_value(c_[hover_]))});
    }
    for (const auto& pane : panes_) {
        for (const auto& line : pane.lines) {
            if (hover_ < line.v.size() && finite(line.v[hover_]))
                rows.push_back({line.name, pane.percent ? cs::percent_text(line.v[hover_], 2, false)
                                                        : format_value(line.v[hover_])});
        }
    }
    for (const auto& m : markers_)
        if (m.index == hover_ && !m.text.isEmpty())
            rows.push_back({m.up ? tr("Buy") : tr("Sell"), m.text});
    show_tip(pos.toPoint(), cs::tooltip_html(time_text(t_[hover_], intraday), rows));
    update();
}

void QsChart::on_hover_left() {
    hover_ = -1;
    update();
}

// ── histogram ────────────────────────────────────────────────────────────────

QsHistogram::QsHistogram(QWidget* parent) : ui::PaintedChart(parent) {
    setMinimumHeight(160);
    setContentsMargins(4, 6, 8, 2);
}

void QsHistogram::set_data(const QVector<double>& counts, const QVector<double>& edges,
                           const QVector<QPair<double, QString>>& marks) {
    counts_ = counts;
    edges_ = edges;
    marks_ = marks;
    invalidate();
}

void QsHistogram::paint_chart(QPainter& p, const QRectF& r) {
    if (edges_.size() != counts_.size() + 1)
        return;
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF plot(r.left() + kLeftAxis, r.top() + 4, r.width() - kLeftAxis, r.height() - kBottomAxis - 4);
    double maxc = 0;
    for (double c : counts_)
        maxc = std::max(maxc, c);
    if (maxc <= 0)
        maxc = 1;
    const double x0 = edges_.front(), x1 = edges_.back();
    auto x_of = [&](double v) { return plot.left() + (v - x0) / (x1 - x0) * plot.width(); };
    const QVector<double> yt = cs::nice_ticks(0, maxc, 4);
    cs::draw_value_axis(p, plot, yt, 0, maxc, Qt::Vertical, [](double v) { return QString::number(v, 'f', 0); });
    const QVector<double> xt = cs::nice_ticks(x0, x1, std::max(3, int(plot.width() / 90)));
    cs::draw_value_axis(p, plot, xt, x0, x1, Qt::Horizontal, [](double v) { return cs::percent_text(v, 0); });
    for (int i = 0; i < counts_.size(); ++i) {
        const double left = x_of(edges_[i]), right = x_of(edges_[i + 1]);
        const double h = counts_[i] / maxc * plot.height();
        const double mid = (edges_[i] + edges_[i + 1]) / 2;
        QColor col = mid >= 0 ? QColor(ui::colors::POSITIVE) : QColor(ui::colors::NEGATIVE);
        col.setAlphaF(0.75);
        p.fillRect(QRectF(left + 0.5, plot.bottom() - h, std::max(1.0, right - left - 1), h), col);
    }
    p.setFont(cs::font(-3));
    for (const auto& m : marks_) {
        if (m.first < x0 || m.first > x1)
            continue;
        const double x = x_of(m.first);
        p.setPen(QPen(cs::label_color(), 1, Qt::DashLine));
        p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
        p.setPen(cs::label_color());
        p.drawText(QPointF(x + 3, plot.top() + 10), m.second);
    }
}

} // namespace fincept::screens::quant_studio
