// QuantStudioScreen — runs (backtest, sweeps, walk-forward, Monte Carlo,
// indicator preview, data import, live paper) and rendering their results.

#include "screens/quant_studio/QuantStudioScreen.h"

#include "screens/quant_studio/QsChart.h"
#include "screens/quant_studio/QsCodeEditor.h"
#include "services/quant_studio/QsBrokerExecutor.h"
#include "services/quant_studio/QuantStudioClient.h"
#include "ui/theme/Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QGridLayout>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QStyle>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimeZone>

#include <algorithm>
#include <cmath>
#include <limits>

namespace fincept::screens {

using quant_studio::QsChart;
using quant_studio::QsCodeEditor;

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr int kLiveMaxBars = 600;

/// Sorts by the number it holds, not by its text.
class NumItem : public QTableWidgetItem {
  public:
    NumItem(double v, const QString& text) : QTableWidgetItem(text) {
        setData(Qt::UserRole + 7, v);
        setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    }
    bool operator<(const QTableWidgetItem& o) const override {
        const QVariant a = data(Qt::UserRole + 7), b = o.data(Qt::UserRole + 7);
        if (a.isValid() && b.isValid())
            return a.toDouble() < b.toDouble();
        return QTableWidgetItem::operator<(o);
    }
};

QString num(const QJsonValue& v, int decimals = 2) {
    if (v.isNull() || v.isUndefined())
        return QStringLiteral("—");
    if (v.isString())
        return v.toString();
    if (v.isBool())
        return v.toBool() ? QStringLiteral("yes") : QStringLiteral("no");
    return QLocale().toString(v.toDouble(), 'f', decimals);
}

QTableWidgetItem* num_item(const QJsonValue& v, int decimals = 2, bool colour = false) {
    if (v.isNull() || v.isUndefined() || !v.isDouble())
        return new QTableWidgetItem(num(v, decimals));
    auto* it = new NumItem(v.toDouble(), num(v, decimals));
    if (colour && v.toDouble() != 0)
        it->setForeground(v.toDouble() > 0 ? QColor(ui::colors::POSITIVE) : QColor(ui::colors::NEGATIVE));
    return it;
}

QVector<double> to_vec(const QJsonArray& a) {
    QVector<double> out;
    out.reserve(a.size());
    for (const auto& v : a)
        out.push_back(v.isDouble() ? v.toDouble() : kNaN);
    return out;
}

QVector<qint64> to_times(const QJsonArray& a) {
    QVector<qint64> out;
    out.reserve(a.size());
    for (const auto& v : a)
        out.push_back(qint64(v.toDouble()));
    return out;
}

qint64 parse_ts_ms(const QString& s) {
    QDateTime dt = QDateTime::fromString(s.left(19), QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    if (!dt.isValid())
        dt = QDateTime::fromString(s.left(10), QStringLiteral("yyyy-MM-dd"));
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    dt.setTimeZone(QTimeZone::UTC);
#else
    dt.setTimeSpec(Qt::UTC);
#endif
    return dt.isValid() ? dt.toMSecsSinceEpoch() : -1;
}

int nearest_index(const QVector<qint64>& t, qint64 ms) {
    if (t.isEmpty() || ms < 0)
        return -1;
    const auto it = std::lower_bound(t.begin(), t.end(), ms);
    if (it == t.end())
        return int(t.size()) - 1;
    return int(it - t.begin());
}

QString json_compact(const QJsonValue& v) {
    QString s = QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact));
    return s.mid(1).chopped(1);
}

} // namespace

// ── requests ─────────────────────────────────────────────────────────────────

QJsonObject QuantStudioScreen::base_request(const QString& cmd) const {
    QJsonObject data{{"source", source_->currentData().toString()},
                     {"symbol", symbol_->text().trimmed()},
                     {"timeframe", timeframe_->currentText()}};
    if (!start_->text().trimmed().isEmpty())
        data.insert("start", start_->text().trimmed());
    if (!end_->text().trimmed().isEmpty())
        data.insert("end", end_->text().trimmed());
    if (source_->currentData().toString() == QLatin1String("ibkr")) {
        // the gateway of the IBKR account picked for execution, else of the first IBKR account
        const bool exec_ibkr = exec_account_->currentData(Qt::UserRole + 4).toString() == QLatin1String("ibkr");
        data.insert("gateway", services::QsBrokerExecutor::ibkr_gateway(
                                   exec_ibkr ? exec_account_->currentData().toString() : QString()));
        if (exec_ibkr && !exec_exchange_->currentText().trimmed().isEmpty())
            data.insert("exchange", exec_exchange_->currentText().trimmed());
    }
    QJsonObject cfg{{"capital", capital_->value()},
                    {"commission_pct", commission_bps_->value() / 1e4},
                    {"slippage_bps", slippage_bps_->value()},
                    {"allow_short", allow_short_->isChecked()}};
    QJsonObject req{{"cmd", cmd}, {"data", data}, {"config", cfg}};
    if (auto* ed = current_editor()) {
        req.insert("code", ed->toPlainText());
        req.insert("filename", current_path());
    }
    const QJsonObject params = param_values();
    if (!params.isEmpty())
        req.insert("params", params);
    return req;
}

void QuantStudioScreen::run_primary() {
    if (current_is_indicator())
        run_indicator_preview();
    else
        run_backtest();
}

void QuantStudioScreen::run_backtest() {
    if (!current_editor()) {
        show_error(tr("Open or create a strategy first."));
        return;
    }
    stash_params();
    QJsonObject req = base_request(QStringLiteral("backtest"));
    req.insert("save_run", true);
    start_job(Job::Backtest, req, tr("Backtesting %1 on %2 %3…")
                                      .arg(QFileInfo(current_path()).fileName(), symbol_->text(),
                                           timeframe_->currentText()));
}

void QuantStudioScreen::run_optimize() {
    stash_params();
    const QJsonObject grid = param_grid();
    if (grid.isEmpty()) {
        show_error(tr("Add at least one sweep range in the Parameters panel (e.g. 5:50:5 or 10,20,50)."));
        return;
    }
    QJsonObject req = base_request(QStringLiteral("optimize"));
    req.insert("grid", grid);
    req.insert("objective", objective_->currentText());
    start_job(Job::Optimize, req, tr("Optimising for %1…").arg(objective_->currentText()));
}

void QuantStudioScreen::run_walkforward() {
    stash_params();
    QJsonObject req = base_request(QStringLiteral("walkforward"));
    const QJsonObject grid = param_grid();
    if (!grid.isEmpty())
        req.insert("grid", grid);
    req.insert("folds", folds_->value());
    req.insert("anchored", anchored_->isChecked());
    req.insert("objective", objective_->currentText());
    start_job(Job::WalkForward, req,
              grid.isEmpty() ? tr("Walk-forward with fixed parameters…") : tr("Walk-forward with re-optimisation…"));
}

void QuantStudioScreen::run_montecarlo() {
    stash_params();
    QJsonObject req = base_request(QStringLiteral("montecarlo"));
    req.insert("runs", mc_runs_->value());
    req.insert("method", mc_method_->currentData().toString());
    start_job(Job::MonteCarlo, req, tr("Monte Carlo, %1 runs…").arg(mc_runs_->value()));
}

void QuantStudioScreen::run_indicator_preview() {
    QJsonObject req = base_request(QStringLiteral("indicator"));
    req.remove("params");
    start_job(Job::Indicator, req, tr("Computing %1…").arg(QFileInfo(current_path()).fileName()));
}

void QuantStudioScreen::import_data() {
    QJsonObject req = base_request(QStringLiteral("import"));
    req.remove("code");
    req.remove("params");
    if (source_->currentData().toString() == QLatin1String("csv")) {
        show_error(tr("Pick a remote source (Yahoo, LSE Data) or Synthetic to import from."));
        return;
    }
    start_job(Job::Import, req, tr("Importing %1 %2…").arg(symbol_->text(), timeframe_->currentText()));
}

void QuantStudioScreen::start_job(Job job, const QJsonObject& req, const QString& label) {
    if (job_ != Job::None) {
        show_error(tr("Another job is running; cancel it first."));
        return;
    }
    if (auto* ed = current_editor())
        ed->set_error_line(0);
    job_ = job;
    set_busy(true, label);
    log(label);
    job_token_ = client_->request(
        req, [this, job](bool ok, const QJsonObject& res, const QString& err) { on_reply(job, ok, res, err); },
        [this](int done, int total) {
            progress_->setRange(0, total);
            progress_->setValue(done);
            status_->setText(tr("%1 / %2").arg(done).arg(total));
        });
}

void QuantStudioScreen::cancel_job() {
    if (job_token_)
        job_token_->store(true);
}

void QuantStudioScreen::finish_job() {
    job_ = Job::None;
    job_token_.reset();
    set_busy(false);
}

void QuantStudioScreen::set_busy(bool busy, const QString& label) {
    const bool ind = current_is_indicator();
    run_btn_->setEnabled(!busy);
    opt_btn_->setEnabled(!busy && !ind);
    wf_btn_->setEnabled(!busy && !ind);
    mc_btn_->setEnabled(!busy && !ind);
    fwd_btn_->setEnabled(!busy && !ind);
    cancel_btn_->setEnabled(busy);
    progress_->setVisible(busy);
    progress_->setRange(0, 0); // indeterminate until the first PROGRESS line
    if (busy)
        status_->setText(label);
}

void QuantStudioScreen::log(const QString& line, bool error) {
    const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    console_->appendPlainText(QStringLiteral("[%1] %2%3").arg(ts, error ? QStringLiteral("ERROR ") : QString(), line));
}

void QuantStudioScreen::show_error(const QString& error) {
    log(error, true);
    QString first = error.section(QLatin1Char('\n'), 0, 0);
    status_->setText(first.left(220));
    status_->setStyleSheet(QStringLiteral("color:%1;").arg(ui::colors::NEGATIVE()));
    // point at the line in the user's file when the traceback names it
    const QString path = current_path();
    int line = 0;
    if (!path.isEmpty()) {
        const QRegularExpression re(QStringLiteral("File \"%1\", line (\\d+)").arg(QRegularExpression::escape(path)));
        auto it = re.globalMatch(error);
        while (it.hasNext())
            line = it.next().captured(1).toInt();
    }
    if (line == 0) {
        const auto m = QRegularExpression(QStringLiteral("SyntaxError line (\\d+)")).match(error);
        if (m.hasMatch())
            line = m.captured(1).toInt();
    }
    if (line > 0)
        if (auto* ed = current_editor())
            ed->set_error_line(line);
}

// ── forward test ─────────────────────────────────────────────────────────────

void QuantStudioScreen::run_forward() {
    if (!current_editor() || current_is_indicator()) {
        show_error(tr("Open a strategy to forward test."));
        return;
    }
    stash_params();
    QJsonObject req = base_request(QStringLiteral("forward_update"));
    start_job(Job::Forward, req, tr("Updating the forward test of %1 on %2 %3…")
                                     .arg(QFileInfo(current_path()).fileName(), symbol_->text(),
                                          timeframe_->currentText()));
}

void QuantStudioScreen::start_forward(bool replace) {
    if (!current_editor() || current_is_indicator()) {
        show_error(tr("Open a strategy to forward test."));
        return;
    }
    if (source_->currentData().toString() == QLatin1String("synthetic")) {
        show_error(tr("A forward test needs real prices: pick Yahoo Finance, Interactive Brokers, LSE Data or the "
                      "local data library as the source."));
        return;
    }
    stash_params();
    QStringList params;
    const QJsonObject pv = param_values();
    for (auto it = pv.begin(); it != pv.end(); ++it)
        params << QStringLiteral("%1=%2").arg(it.key(), it.value().toVariant().toString());
    const QString strategy = strategy_name_.isEmpty() ? QFileInfo(current_path()).completeBaseName() : strategy_name_;
    QMessageBox box(QMessageBox::Question, replace ? tr("Start the forward test over?") : tr("Start a forward test?"),
                    QString(), QMessageBox::NoButton, this);
    box.setTextFormat(Qt::RichText);
    box.setText(
        tr("<p>Paper trade <b>%1</b> on <b>%2 %3</b> (%4) from now on.</p>"
           "<p>The code, parameters (%5), capital %6 and costs (%7 bps commission, %8 bps slippage) are "
           "<b>locked</b> now. Every bar that completes after this moment is traded by the backtest's rules: "
           "decide at the close, fill at the next open. Earlier bars only warm the indicators up.</p>"
           "<p>Nothing has to stay running: choose <i>Update</i> whenever you like and it replays the new bars. "
           "Editing the file later does not change the test.</p>%9")
            .arg(strategy.toHtmlEscaped(), symbol_->text().toHtmlEscaped(), timeframe_->currentText(),
                 source_->currentText().toHtmlEscaped(),
                 params.isEmpty() ? tr("defaults") : params.join(QStringLiteral(", ")).toHtmlEscaped(),
                 QLocale().toString(capital_->value(), 'f', 0), QString::number(commission_bps_->value()),
                 QString::number(slippage_bps_->value()),
                 replace ? tr("<p><b>This replaces the existing forward test and its record.</b></p>") : QString()));
    auto* go = box.addButton(replace ? tr("Start over") : tr("Start forward test"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    if (box.clickedButton() != go)
        return;
    QJsonObject req = base_request(QStringLiteral("forward_start"));
    req.insert("replace", replace);
    start_job(Job::ForwardStart, req, tr("Starting a forward test of %1 on %2…").arg(strategy, symbol_->text()));
}

void QuantStudioScreen::delete_forward() {
    if (!current_editor() || current_is_indicator())
        return;
    stash_params();
    // find this strategy + instrument's test first, then confirm by name
    QJsonObject look = base_request(QStringLiteral("forward_update"));
    client_->request(look, [this](bool ok, const QJsonObject& res, const QString& error) {
        if (!ok) {
            show_error(error);
            return;
        }
        const QString id = res.value("id").toString().isEmpty() ? res.value("forward").toObject().value("id").toString()
                                                                 : res.value("id").toString();
        if (!res.value("exists").toBool()) {
            status_->setText(tr("No forward test for this strategy on %1 %2.").arg(symbol_->text(),
                                                                                   timeframe_->currentText()));
            return;
        }
        if (QMessageBox::question(this, tr("Delete forward test"),
                                  tr("Delete the forward test %1 and its record? This cannot be undone.").arg(id),
                                  QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
            return;
        client_->request(QJsonObject{{"cmd", "forward_remove"}, {"id", id}},
                         [this, id](bool ok2, const QJsonObject&, const QString& err2) {
                             if (!ok2) {
                                 show_error(err2);
                                 return;
                             }
                             log(tr("Forward test %1 deleted.").arg(id));
                             status_->setText(tr("Forward test deleted."));
                         });
    });
}

void QuantStudioScreen::render_forward(const QJsonObject& res) {
    render_backtest(res);
    const QJsonObject f = res.value("forward").toObject();
    const QJsonObject s = res.value("stats").toObject();
    const QJsonObject pos = f.value("position").toObject();
    forward_id_ = f.value("id").toString();
    const QString since = f.value("started").toString().left(16);
    const double qty = pos.value("qty").toDouble();
    const QString pos_txt = qty == 0 ? tr("flat")
                                     : tr("%1 %2 @ %3 (open P&L %4)")
                                           .arg(qty > 0 ? tr("long") : tr("short"), num(std::abs(qty), 2),
                                                num(pos.value("avg_price"), 5), num(pos.value("unrealised"), 2));
    QStringList next;
    for (const auto& v : f.value("pending").toArray()) {
        const QJsonObject o = v.toObject();
        QString what = o.value("kind").toString() == QLatin1String("close") ? tr("close the position")
                                                                            : o.value("side").toString().toUpper();
        if (o.value("kind").toString() != QLatin1String("close")) {
            if (!o.value("qty").isNull())
                what += tr(" %1 units").arg(num(o.value("qty"), 2));
            else if (!o.value("pct").isNull())
                what += tr(" %1× equity").arg(num(o.value("pct"), 2));
            if (!o.value("sl").isNull())
                what += tr(", stop %1").arg(num(o.value("sl"), 5));
            if (!o.value("tp").isNull())
                what += tr(", target %1").arg(num(o.value("tp"), 5));
        }
        next << what;
    }
    const QString next_txt = next.isEmpty() ? tr("no order") : next.join(QStringLiteral("; "));
    headline_->setText(tr("FORWARD TEST %1 on %2 %3 since %4 — paper equity %5 (%6%) · %7 live bars · %8 · next "
                          "open (%9): %10")
                           .arg(f.value("strategy").toString(), res.value("symbol").toString(),
                                res.value("timeframe").toString(), since, num(f.value("equity"), 0),
                                num(s.value("total_return_pct")), num(f.value("bars_live"), 0), pos_txt,
                                f.value("next_bar_opens").toString().left(16), next_txt));
    status_->setText(tr("Forward test: last complete bar %1 · next open %2: %3")
                         .arg(f.value("last_bar").toString().left(16), f.value("next_bar_opens").toString().left(16),
                              next_txt));
    log(tr("Forward test %1: equity %2, %3, next open: %4")
            .arg(forward_id_, num(f.value("equity"), 2), pos_txt, next_txt));
    if (f.value("bars_live").toInt() == 0)
        log(tr("No bar has completed since the start yet. Update again after the next %1 bar closes.")
                .arg(res.value("timeframe").toString()));
    if (f.value("code_changed").toBool())
        log(tr("The strategy file changed since this forward test started. The test keeps trading the locked copy; "
               "use Start over to test the edited version."),
            true);
}

void QuantStudioScreen::on_reply(Job job, bool ok, const QJsonObject& res, const QString& error) {
    finish_job();
    status_->setStyleSheet(QString());
    if (!ok) {
        const QString tb = res.value("traceback").toString();
        show_error(tb.isEmpty() ? error : error + QStringLiteral("\n") + tb);
        results_->setCurrentWidget(console_);
        return;
    }
    switch (job) {
    case Job::Backtest:
        render_backtest(res);
        break;
    case Job::Optimize:
        render_optimize(res);
        break;
    case Job::WalkForward:
        render_walkforward(res);
        break;
    case Job::MonteCarlo:
        render_montecarlo(res);
        break;
    case Job::Indicator:
        render_indicator(res);
        break;
    case Job::Forward:
        if (!res.value("exists").toBool(true)) {
            start_forward(false); // none yet for this strategy + instrument: offer to start one
            break;
        }
        [[fallthrough]];
    case Job::ForwardStart:
        render_forward(res);
        break;
    case Job::Import:
        status_->setText(tr("Imported %1 bars into %2").arg(res.value("bars").toInt())
                             .arg(QFileInfo(res.value("file").toString()).fileName()));
        log(status_->text());
        workspace_loaded_ = false;
        load_workspace();
        break;
    default:
        break;
    }
}

// ── backtest ─────────────────────────────────────────────────────────────────

void QuantStudioScreen::render_backtest(const QJsonObject& res) {
    const QJsonObject s = res.value("stats").toObject();
    const double ret = s.value("total_return_pct").toDouble();
    const QString sign = ret >= 0 ? QStringLiteral("+") : QString();
    headline_->setText(tr("%1 on %2 %3 — return %4%5% (buy & hold %6%) · Sharpe %7 · max drawdown %8% · %9 trades")
                           .arg(res.value("strategy").toString(), res.value("symbol").toString(),
                                res.value("timeframe").toString(), sign, num(s.value("total_return_pct")),
                                num(s.value("buy_hold_return_pct")), num(s.value("sharpe")),
                                num(s.value("max_drawdown_pct")), num(s.value("trades"), 0)));

    struct Row {
        const char* key;
        const char* label;
        int dec;
        bool colour;
    };
    static const Row kRows[] = {
        {"total_return_pct", QT_TR_NOOP("Total return %"), 2, true},
        {"buy_hold_return_pct", QT_TR_NOOP("Buy & hold %"), 2, true},
        {"cagr_pct", QT_TR_NOOP("CAGR %"), 2, true},
        {"final_equity", QT_TR_NOOP("Final equity"), 0, false},
        {"sharpe", QT_TR_NOOP("Sharpe"), 2, true},
        {"sortino", QT_TR_NOOP("Sortino"), 2, true},
        {"calmar", QT_TR_NOOP("Calmar"), 2, true},
        {"volatility_pct", QT_TR_NOOP("Volatility %"), 2, false},
        {"max_drawdown_pct", QT_TR_NOOP("Max drawdown %"), 2, true},
        {"max_drawdown_bars", QT_TR_NOOP("Longest drawdown (bars)"), 0, false},
        {"var95_pct", QT_TR_NOOP("VaR 95% (per bar) %"), 2, true},
        {"cvar95_pct", QT_TR_NOOP("CVaR 95% %"), 2, true},
        {"alpha_pct", QT_TR_NOOP("Alpha (ann.) %"), 2, true},
        {"beta", QT_TR_NOOP("Beta"), 2, false},
        {"time_in_market_pct", QT_TR_NOOP("Time in market %"), 1, false},
        {"trades", QT_TR_NOOP("Trades"), 0, false},
        {"win_rate_pct", QT_TR_NOOP("Win rate %"), 1, false},
        {"profit_factor", QT_TR_NOOP("Profit factor"), 2, false},
        {"expectancy", QT_TR_NOOP("Expectancy / trade"), 2, true},
        {"avg_trade_pct", QT_TR_NOOP("Avg trade %"), 2, true},
        {"best_trade_pct", QT_TR_NOOP("Best trade %"), 2, true},
        {"worst_trade_pct", QT_TR_NOOP("Worst trade %"), 2, true},
        {"avg_bars_held", QT_TR_NOOP("Avg bars held"), 1, false},
        {"max_consec_losses", QT_TR_NOOP("Max losing streak"), 0, false},
        {"total_commission", QT_TR_NOOP("Commission paid"), 2, false},
        {"long_trades", QT_TR_NOOP("Long / short trades"), 0, false},
    };
    const int n = int(std::size(kRows));
    const int rows = (n + 1) / 2;
    stats_->setRowCount(rows);
    for (int i = 0; i < n; ++i) {
        const Row& r = kRows[i];
        const int row = i % rows, col = (i / rows) * 2;
        stats_->setItem(row, col, new QTableWidgetItem(tr(r.label)));
        QJsonValue v = s.value(QLatin1String(r.key));
        QTableWidgetItem* item;
        if (QLatin1String(r.key) == QLatin1String("long_trades"))
            item = new QTableWidgetItem(QStringLiteral("%1 / %2").arg(num(v, 0), num(s.value("short_trades"), 0)));
        else
            item = num_item(v, r.dec, r.colour);
        item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        stats_->setItem(row, col + 1, item);
    }
    // give the metrics table exactly the width it needs; the equity chart takes the rest
    stats_->resizeColumnsToContents();
    if (auto* split = qobject_cast<QSplitter*>(stats_->parentWidget())) {
        int need = stats_->frameWidth() * 2 + 4;
        for (int c = 0; c < stats_->columnCount(); ++c)
            need += stats_->columnWidth(c);
        const int total = split->width();
        if (total > need + 200)
            split->setSizes({need, total - need});
    }

    // trades
    last_trades_ = res.value("trades").toArray();
    trades_->setSortingEnabled(false);
    trades_->setRowCount(int(last_trades_.size()));
    for (int i = 0; i < last_trades_.size(); ++i) {
        const QJsonObject t = last_trades_.at(i).toObject();
        int c = 0;
        trades_->setItem(i, c++, new NumItem(i + 1, QString::number(i + 1)));
        auto* side = new QTableWidgetItem(t.value("side").toString());
        side->setForeground(t.value("side").toString() == QLatin1String("long") ? QColor(ui::colors::POSITIVE)
                                                                                : QColor(ui::colors::NEGATIVE));
        trades_->setItem(i, c++, side);
        trades_->setItem(i, c++, new QTableWidgetItem(t.value("entry_time").toString().left(16)));
        trades_->setItem(i, c++, new QTableWidgetItem(t.value("exit_time").toString().left(16)));
        trades_->setItem(i, c++, num_item(t.value("qty"), 4));
        trades_->setItem(i, c++, num_item(t.value("entry_price"), 4));
        trades_->setItem(i, c++, num_item(t.value("exit_price"), 4));
        trades_->setItem(i, c++, num_item(t.value("pnl"), 2, true));
        trades_->setItem(i, c++, num_item(t.value("return_pct"), 2, true));
        trades_->setItem(i, c++, num_item(t.value("bars_held"), 0));
        trades_->setItem(i, c++, new QTableWidgetItem(t.value("exit_reason").toString()));
        trades_->setItem(i, c++, num_item(t.value("mae_pct"), 2, true));
        trades_->setItem(i, c++, num_item(t.value("mfe_pct"), 2, true));
    }
    trades_->setSortingEnabled(true);
    trades_->resizeColumnsToContents();

    render_series(res.value("series").toObject(), last_trades_, true);

    for (const auto& l : res.value("logs").toArray()) {
        const QJsonObject o = l.toObject();
        log(QStringLiteral("%1  %2").arg(o.value("ts").toString(), o.value("msg").toString()));
    }
    log(tr("Backtest finished in %1 s over %2 bars%3")
            .arg(res.value("elapsed_s").toDouble(), 0, 'f', 2)
            .arg(res.value("bars").toInt())
            .arg(res.contains("saved_as") ? tr(" — saved to runs/%1").arg(res.value("saved_as").toString())
                                          : QString()));
    status_->setText(headline_->text());
    results_->setCurrentIndex(0);
}

void QuantStudioScreen::render_series(const QJsonObject& series, const QJsonArray& trades, bool with_equity) {
    const QVector<qint64> t = to_times(series.value("t").toArray());
    price_chart_->set_time(t);
    price_chart_->set_ohlc(to_vec(series.value("open").toArray()), to_vec(series.value("high").toArray()),
                           to_vec(series.value("low").toArray()), to_vec(series.value("close").toArray()));

    QsChart::Pane price;
    price.title = symbol_->text();
    price.candles = true;
    price.weight = 3;
    // non-overlay lines are grouped by prefix: "macd.signal" goes with "macd.macd"
    QVector<QString> group_order;
    QHash<QString, QsChart::Pane> groups;
    int colour = 0;
    for (const auto& v : series.value("indicators").toArray()) {
        const QJsonObject o = v.toObject();
        QsChart::Line line;
        line.name = o.value("name").toString();
        line.v = to_vec(o.value("values").toArray());
        line.color = ui::colors::chart_color(colour++);
        if (o.value("overlay").toBool()) {
            price.lines.push_back(line);
            continue;
        }
        const QString key = line.name.section(QLatin1Char('.'), 0, 0);
        if (!groups.contains(key)) {
            QsChart::Pane p;
            p.title = key;
            p.weight = 1;
            if (key.startsWith(QLatin1String("rsi")) || key == QLatin1String("mfi"))
                p.hlines = {30, 70};
            else if (key.startsWith(QLatin1String("stoch")))
                p.hlines = {20, 80};
            groups.insert(key, p);
            group_order.push_back(key);
        }
        if (line.name.endsWith(QLatin1String(".hist")))
            line.area = true;
        groups[key].lines.push_back(line);
    }
    QVector<QsChart::Pane> panes{price};
    for (int i = 0; i < group_order.size() && i < 3; ++i)
        panes.push_back(groups.value(group_order[i]));
    price_chart_->set_panes(panes);

    QVector<QsChart::Marker> markers;
    const QVector<double> lows = to_vec(series.value("low").toArray());
    const QVector<double> highs = to_vec(series.value("high").toArray());
    for (const auto& tv : trades) {
        const QJsonObject tr_ = tv.toObject();
        const bool is_long = tr_.value("side").toString() == QLatin1String("long");
        const int ei = nearest_index(t, parse_ts_ms(tr_.value("entry_time").toString()));
        const int xi = nearest_index(t, parse_ts_ms(tr_.value("exit_time").toString()));
        const QString text = QStringLiteral("%1 @ %2").arg(tr_.value("side").toString(), num(tr_.value("entry_price"), 4));
        if (ei >= 0)
            markers.push_back({ei, is_long ? lows.value(ei) : highs.value(ei), is_long, text});
        if (xi >= 0)
            markers.push_back({xi, is_long ? highs.value(xi) : lows.value(xi), !is_long,
                               QStringLiteral("exit (%1) %2%").arg(tr_.value("exit_reason").toString(),
                                                                  num(tr_.value("return_pct")))});
    }
    price_chart_->set_markers(markers);

    if (with_equity) {
        equity_chart_->set_time(t);
        QsChart::Pane eq;
        eq.title = tr("Equity");
        eq.weight = 3;
        eq.lines.push_back({tr("Strategy"), to_vec(series.value("equity").toArray()), ui::colors::AMBER, false, false});
        eq.lines.push_back({tr("Buy & hold"), to_vec(series.value("benchmark").toArray()),
                            QColor(ui::colors::TEXT_TERTIARY), true, false});
        QsChart::Pane dd;
        dd.title = tr("Drawdown");
        dd.percent = true;
        dd.weight = 1;
        dd.lines.push_back({tr("Drawdown %"), to_vec(series.value("drawdown").toArray()),
                            QColor(ui::colors::NEGATIVE), false, true});
        equity_chart_->set_panes({eq, dd});
    }
}

// ── optimise ─────────────────────────────────────────────────────────────────

void QuantStudioScreen::render_optimize(const QJsonObject& res) {
    const QJsonArray rows = res.value("results").toArray();
    const QJsonObject best = res.value("best").toObject();
    opt_summary_->setText(
        best.isEmpty()
            ? tr("%1 combinations — none produced enough trades to score.").arg(res.value("combinations").toInt())
            : tr("%1 combinations by %2. Best: %3 → score %4, return %5%, max DD %6%. In-sample only: confirm "
                 "with Walk-forward before trusting it.")
                  .arg(res.value("combinations").toInt())
                  .arg(res.value("objective").toString(),
                       QString::fromUtf8(QJsonDocument(best.value("params").toObject()).toJson(QJsonDocument::Compact)),
                       num(best.value("score"), 3), num(best.value("stats").toObject().value("total_return_pct")),
                       num(best.value("stats").toObject().value("max_drawdown_pct"))));
    QStringList pnames;
    if (!rows.isEmpty())
        pnames = rows.first().toObject().value("params").toObject().keys();
    const QStringList stat_keys = {"total_return_pct", "sharpe", "sortino", "max_drawdown_pct",
                                   "trades",           "win_rate_pct", "profit_factor"};
    const QStringList stat_labels = {tr("Return %"), tr("Sharpe"), tr("Sortino"), tr("Max DD %"),
                                     tr("Trades"),   tr("Win %"),  tr("PF")};
    QStringList headers = pnames;
    headers << tr("Score") << stat_labels;
    opt_table_->setSortingEnabled(false);
    opt_table_->clear();
    opt_table_->setColumnCount(int(headers.size()));
    opt_table_->setHorizontalHeaderLabels(headers);
    opt_table_->setRowCount(int(rows.size()));
    for (int i = 0; i < rows.size(); ++i) {
        const QJsonObject r = rows.at(i).toObject();
        const QJsonObject p = r.value("params").toObject();
        int c = 0;
        for (const QString& k : pnames) {
            QTableWidgetItem* it = p.value(k).isDouble() ? num_item(p.value(k), 4) : new QTableWidgetItem(json_compact(p.value(k)));
            if (c == 0)
                it->setData(Qt::UserRole, QVariant(p));
            opt_table_->setItem(i, c++, it);
        }
        if (pnames.isEmpty()) {
            auto* it = new QTableWidgetItem(QStringLiteral("—"));
            it->setData(Qt::UserRole, QVariant(p));
            opt_table_->setItem(i, c, it);
        }
        opt_table_->setItem(i, c++, num_item(r.value("score"), 4));
        const QJsonObject st = r.value("stats").toObject();
        for (const QString& k : stat_keys)
            opt_table_->setItem(i, c++, num_item(st.value(k), k == QLatin1String("trades") ? 0 : 2,
                                                 k.contains(QLatin1String("return")) || k == QLatin1String("sharpe")));
        if (r.contains("error"))
            opt_table_->item(i, 0)->setToolTip(r.value("error").toString());
    }
    opt_table_->setSortingEnabled(true);
    opt_table_->resizeColumnsToContents();
    if (opt_table_->rowCount() > 0)
        opt_table_->selectRow(0);
    results_->setCurrentIndex(results_->indexOf(opt_table_->parentWidget()));
    status_->setText(tr("Optimisation done: %1 combinations").arg(res.value("combinations").toInt()));
}

// ── walk-forward ─────────────────────────────────────────────────────────────

void QuantStudioScreen::render_walkforward(const QJsonObject& res) {
    const QJsonObject s = res.value("summary").toObject();
    wf_summary_->setText(tr("Out-of-sample: return %1%, max drawdown %2%, %3 of %4 folds profitable, "
                            "walk-forward efficiency %5 (OOS Sharpe ÷ IS Sharpe; above ~0.5 suggests the edge "
                            "survives unseen data).")
                             .arg(num(s.value("oos_total_return_pct")), num(s.value("oos_max_drawdown_pct")))
                             .arg(s.value("profitable_folds").toInt())
                             .arg(s.value("folds").toInt())
                             .arg(num(s.value("walk_forward_efficiency"), 2)));
    const QJsonArray folds = res.value("folds").toArray();
    wf_table_->setRowCount(int(folds.size()));
    for (int i = 0; i < folds.size(); ++i) {
        const QJsonObject f = folds.at(i).toObject();
        const QJsonObject oos = f.value("oos_stats").toObject();
        const QJsonObject is = f.value("is_stats").toObject();
        int c = 0;
        wf_table_->setItem(i, c++, num_item(f.value("fold"), 0));
        wf_table_->setItem(i, c++, new QTableWidgetItem(f.value("is_start").toString().left(10) + QStringLiteral(" → ") +
                                                        f.value("is_end").toString().left(10)));
        wf_table_->setItem(i, c++, new QTableWidgetItem(f.value("oos_start").toString().left(10) + QStringLiteral(" → ") +
                                                        f.value("oos_end").toString().left(10)));
        wf_table_->setItem(i, c++, new QTableWidgetItem(QString::fromUtf8(
                                       QJsonDocument(f.value("params").toObject()).toJson(QJsonDocument::Compact))));
        wf_table_->setItem(i, c++, num_item(is.value("sharpe"), 2, true));
        wf_table_->setItem(i, c++, num_item(oos.value("total_return_pct"), 2, true));
        wf_table_->setItem(i, c++, num_item(oos.value("sharpe"), 2, true));
        wf_table_->setItem(i, c++, num_item(oos.value("max_drawdown_pct"), 2, true));
        wf_table_->setItem(i, c++, num_item(oos.value("trades"), 0));
    }
    wf_table_->resizeColumnsToContents();
    const QJsonObject eq = res.value("oos_equity").toObject();
    wf_chart_->set_time(to_times(eq.value("t").toArray()));
    QsChart::Pane p;
    p.title = tr("Stitched out-of-sample equity");
    p.lines.push_back({tr("OOS equity"), to_vec(eq.value("equity").toArray()), ui::colors::AMBER, false, false});
    wf_chart_->set_panes({p});
    results_->setCurrentIndex(results_->indexOf(wf_table_->parentWidget()->parentWidget()));
    status_->setText(tr("Walk-forward done"));
}

// ── Monte Carlo ──────────────────────────────────────────────────────────────

void QuantStudioScreen::render_montecarlo(const QJsonObject& res) {
    const QJsonObject r = res.value("return_pct").toObject();
    const QJsonObject dd = res.value("max_drawdown_pct").toObject();
    const QVector<QPair<QString, QJsonValue>> rows = {
        {tr("Runs"), res.value("runs")},
        {tr("Trades per run"), res.value("trades")},
        {tr("Return % — 5th pct"), r.value("p5")},
        {tr("Return % — 25th pct"), r.value("p25")},
        {tr("Return % — median"), r.value("p50")},
        {tr("Return % — 75th pct"), r.value("p75")},
        {tr("Return % — 95th pct"), r.value("p95")},
        {tr("Max DD % — median"), dd.value("p50")},
        {tr("Max DD % — 5th pct (bad case)"), dd.value("p5")},
        {tr("Max DD % — worst run"), dd.value("worst")},
        {tr("Probability of a loss %"), res.value("prob_loss_pct")},
        {tr("Probability of ruin %"), res.value("prob_ruin_pct")},
        {tr("Ruin = drawdown beyond %"), res.value("ruin_threshold_pct")},
        {tr("Backtest return %"), res.value("backtest_stats").toObject().value("total_return_pct")},
    };
    mc_table_->setRowCount(int(rows.size()));
    for (int i = 0; i < rows.size(); ++i) {
        mc_table_->setItem(i, 0, new QTableWidgetItem(rows[i].first));
        mc_table_->setItem(i, 1, num_item(rows[i].second, i < 2 ? 0 : 2, i >= 2 && i < 10));
    }
    mc_table_->resizeColumnsToContents();
    const QJsonObject h = res.value("histogram").toObject();
    mc_hist_->set_data(to_vec(h.value("counts").toArray()), to_vec(h.value("edges").toArray()),
                       {{r.value("p5").toDouble(), tr("5%")},
                        {r.value("p50").toDouble(), tr("median")},
                        {r.value("p95").toDouble(), tr("95%")}});
    results_->setCurrentIndex(results_->indexOf(mc_table_->parentWidget()));
    status_->setText(tr("Monte Carlo done: median return %1%").arg(num(r.value("p50"))));
}

// ── indicators ───────────────────────────────────────────────────────────────

void QuantStudioScreen::render_indicator(const QJsonObject& res) {
    render_series(res.value("series").toObject(), {}, false);
    results_->setCurrentWidget(price_chart_);
    QStringList names;
    for (const auto& v : res.value("computed").toArray())
        names << v.toString();
    status_->setText(tr("Previewed %1 — save the file to use it in strategies as ta.<name>").arg(names.join(", ")));
}

void QuantStudioScreen::render_indicator_registry(const QJsonArray& list, const QJsonArray& errors) {
    ind_table_->setSortingEnabled(false);
    ind_table_->setRowCount(int(list.size()));
    for (int i = 0; i < list.size(); ++i) {
        const QJsonObject o = list.at(i).toObject();
        QStringList inputs;
        for (const auto& v : o.value("inputs").toArray())
            inputs << v.toString();
        QStringList params;
        const QJsonObject p = o.value("params").toObject();
        for (auto it = p.begin(); it != p.end(); ++it)
            params << QStringLiteral("%1=%2").arg(it.key(), json_compact(it.value()));
        QString name = o.value("name").toString();
        QStringList outs;
        for (const auto& v : o.value("outputs").toArray())
            outs << v.toString();
        if (!outs.isEmpty())
            name += QStringLiteral(" → ") + outs.join(QLatin1Char(','));
        ind_table_->setItem(i, 0, new QTableWidgetItem(name));
        ind_table_->setItem(i, 1, new QTableWidgetItem(o.value("overlay").toBool() ? tr("price") : tr("own pane")));
        ind_table_->setItem(i, 2, new QTableWidgetItem(inputs.join(QStringLiteral(", "))));
        ind_table_->setItem(i, 3, new QTableWidgetItem(params.join(QStringLiteral(", "))));
        auto* src = new QTableWidgetItem(o.value("source").toString());
        if (o.value("source").toString() != QLatin1String("builtin"))
            src->setForeground(QColor(ui::colors::AMBER));
        ind_table_->setItem(i, 4, src);
        ind_table_->setItem(i, 5, new QTableWidgetItem(o.value("doc").toString()));
    }
    ind_table_->setSortingEnabled(true);
    ind_table_->resizeColumnsToContents();
    for (const auto& e : errors)
        log(tr("Indicator file failed to load: %1").arg(e.toString()), true);
}

// ── live (paper) ─────────────────────────────────────────────────────────────

void QuantStudioScreen::reset_live_view() {
    live_t_.clear();
    live_o_.clear();
    live_h_.clear();
    live_l_.clear();
    live_c_.clear();
    live_ind_.clear();
    live_overlays_.clear();
    live_equity_.clear();
    live_fills_->setRowCount(0);
    live_chart_->clear_all();
    live_account_->clear();
}

void QuantStudioScreen::toggle_live() {
    if (client_->live_running()) {
        stop_live_with_prompt();
        return;
    }
    if (!current_editor() || current_is_indicator()) {
        show_error(tr("Open a strategy to run live."));
        return;
    }
    const QString src = source_->currentData().toString();
    if (src == QLatin1String("csv")) {
        show_error(tr("The local data library has no live feed. Pick Interactive Brokers, LSE Data, Yahoo or Synthetic."));
        return;
    }
    stash_params();
    QJsonObject req = base_request(QStringLiteral("live"));

    // Where the orders go: the local simulation, or a broker account via the terminal.
    const QString account_id = exec_account_->currentData().toString();
    const bool to_broker = !account_id.isEmpty();
    if (exec_->armed() && std::abs(exec_->executed()) > 0) {
        // the previous broker run still holds a position this executor is tracking
        QMessageBox box(QMessageBox::Question, tr("Previous run still open"),
                        tr("The previous run still holds %1 %2 at the broker. A new run starts its own count from "
                           "zero, so Flatten would no longer cover it.")
                            .arg(QString::number(exec_->executed(), 'g', 10), exec_->config().symbol),
                        QMessageBox::NoButton, this);
        auto* leave = box.addButton(tr("Leave it in the account"), QMessageBox::DestructiveRole);
        box.addButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() != leave)
            return;
        exec_->forget();
    }
    if (exec_->busy()) {
        show_error(tr("The previous run's last order is still being confirmed. Try again in a moment."));
        return;
    }
    if (to_broker) {
        const bool live = exec_account_->currentData(Qt::UserRole + 1).toBool();
        if (src == QLatin1String("synthetic") && live) {
            show_error(tr("Synthetic prices are made up: they cannot drive a LIVE account. Pick Interactive Brokers, "
                          "LSE Data or Yahoo, or use a PAPER account."));
            return;
        }
        services::QsExecConfig cfg;
        cfg.account_id = account_id;
        cfg.symbol = exec_symbol_->text().trimmed().isEmpty() ? symbol_->text().trimmed() : exec_symbol_->text().trimmed();
        cfg.exchange = exec_exchange_->currentText().trimmed();
        cfg.product = trading::ProductType(exec_product_->currentData().toInt());
        cfg.max_position = exec_max_pos_->value();
        cfg.max_orders = exec_max_orders_->value();
        cfg.fractional = exec_fractional_->isChecked();
        cfg.strategy = strategy_name_.isEmpty() ? QFileInfo(current_path()).completeBaseName() : strategy_name_;
        if (!(cfg.max_position > 0)) {
            show_error(tr("Set Max pos under LIVE EXECUTION: it caps what this run can hold at the broker."));
            return;
        }
        const QString broker_id = exec_account_->currentData(Qt::UserRole + 4).toString();
        if (services::qs_ibkr_needs_conid(broker_id, cfg.symbol)) {
            // IBKR orders carry the contract id: look it up through the account's gateway first
            QJsonObject look{{"cmd", "ibkr_resolve"},
                             {"symbol", cfg.symbol},
                             {"exchange", cfg.exchange},
                             {"gateway", services::QsBrokerExecutor::ibkr_gateway(account_id)}};
            live_btn_->setEnabled(false);
            live_btn_->setText(tr("Looking up…"));
            status_->setText(tr("Looking up %1 at IBKR…").arg(cfg.symbol));
            client_->request(look, [this, req, cfg, live](bool ok, const QJsonObject& res, const QString& error) {
                live_btn_->setEnabled(true);
                live_btn_->setText(tr("● Go live"));
                if (!ok) {
                    show_error(tr("IBKR contract lookup failed: %1").arg(error));
                    return;
                }
                services::QsExecConfig resolved = cfg;
                resolved.symbol = res.value("broker_symbol").toString();
                resolved.instrument_name = res.value("name").toString();
                log(tr("IBKR: %1 on %2 is contract %3 (%4)")
                        .arg(res.value("symbol").toString(), res.value("exchange").toString(),
                             QString::number(res.value("conid").toInteger()), resolved.instrument_name));
                status_->clear();
                begin_broker_live(req, resolved, live);
            }, {}, 60 * 1000);
            return;
        }
        begin_broker_live(req, cfg, live);
        return;
    }
    exec_->forget();
    launch_live(req, false);
}

void QuantStudioScreen::begin_broker_live(QJsonObject req, const services::QsExecConfig& cfg, bool live) {
    if (client_->live_running())
        return; // something started meanwhile
    if (!confirm_broker_run(cfg, exec_account_->currentText(), live))
        return;
    QString err;
    if (!exec_->start(cfg, &err)) {
        show_error(err);
        return;
    }
    req.insert("execution", QStringLiteral("broker"));
    QJsonObject c = req.value("config").toObject();
    c.insert("fractional", cfg.fractional); // the shadow account sizes in units the broker takes
    req.insert("config", c);
    live_orders_->setRowCount(0);
    launch_live(req, true);
}

void QuantStudioScreen::launch_live(const QJsonObject& req, bool to_broker) {
    broker_run_ = to_broker;
    stopping_ = false;
    reset_live_view();
    status_->clear(); // drop an earlier refusal's message
    live_btn_->setText(tr("■ Stop live"));
    exec_account_->setEnabled(false);
    live_quote_->setText(tr("Connecting to %1 for %2…").arg(source_->currentText(), symbol_->text()));
    results_->setCurrentIndex(results_->indexOf(live_chart_->parentWidget()->parentWidget()));
    log(tr("Live session started: %1 %2 %3 → %4")
            .arg(QFileInfo(current_path()).fileName(), symbol_->text(), timeframe_->currentText(),
                 to_broker ? exec_account_->currentText() : tr("local simulation")));
    client_->start_live(
        req, [this](const QJsonObject& ev) { on_live_event(ev); },
        [this](const QString& reason) { on_live_finished(reason); });
    update_exec_status(); // after start: the status reads "running" only once the session exists
}

bool QuantStudioScreen::confirm_broker_run(const services::QsExecConfig& cfg, const QString& account_label,
                                           bool live) {
    const QString what =
        tr("<p>Strategy <b>%1</b> will send <b>%2</b> market orders to <b>%3</b>.</p>"
           "<table>"
           "<tr><td>Instrument</td><td><b>%4</b> %5 · %6%13</td></tr>"
           "<tr><td>Signals from</td><td>%7 %8 %9</td></tr>"
           "<tr><td>Max position</td><td><b>%10</b> units, long or short%11</td></tr>"
           "<tr><td>Max orders</td><td>%12 for this run</td></tr>"
           "</table>"
           "<p>Stops and targets in the code are checked here on every tick and sent as market orders: nothing rests "
           "at the broker. If the terminal, the data feed or the connection stops, the position stays open until you "
           "close it. Execution halts on any rejected or unconfirmed order.</p>")
            .arg(cfg.strategy.toHtmlEscaped(), live ? tr("REAL") : tr("paper"), account_label.toHtmlEscaped(),
                 cfg.symbol.toHtmlEscaped(), cfg.exchange.toHtmlEscaped(), exec_product_->currentText(),
                 source_->currentText(), symbol_->text().toHtmlEscaped(), timeframe_->currentText(),
                 QString::number(cfg.max_position, 'g', 10),
                 allow_short_->isChecked() ? QString() : tr(" (shorts off: long only)"))
            .arg(cfg.max_orders)
            .arg(cfg.instrument_name.isEmpty() ? QString()
                                               : QStringLiteral("<br>") + cfg.instrument_name.toHtmlEscaped());
    QMessageBox box(live ? QMessageBox::Warning : QMessageBox::Question,
                    live ? tr("Trade with real money?") : tr("Start broker paper run?"), what, QMessageBox::NoButton,
                    this);
    box.setTextFormat(Qt::RichText);
    // QMessageBox sizes itself to its text's shortest wrap; give the table room
    if (auto* grid = qobject_cast<QGridLayout*>(box.layout()))
        grid->addItem(new QSpacerItem(fontMetrics().averageCharWidth() * 70, 0, QSizePolicy::Minimum,
                                      QSizePolicy::Expanding),
                      grid->rowCount(), 0, 1, grid->columnCount());
    auto* go = box.addButton(live ? tr("Send real orders") : tr("Start"), QMessageBox::AcceptRole);
    auto* no = box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(no); // Enter never starts a real-money run
    box.exec();
    return box.clickedButton() == go;
}

void QuantStudioScreen::stop_live_with_prompt() {
    if (broker_run_ && exec_->armed() && (std::abs(exec_->executed()) > 0 || exec_->busy())) {
        const QString held = tr("This run holds %1 %2 at the broker")
                                 .arg(QString::number(exec_->executed(), 'g', 10), exec_->config().symbol);
        QMessageBox box(QMessageBox::Question, tr("Stop live"),
                        exec_->busy() ? held + tr(", and an order is still in flight. Close the run's position once "
                                                  "it settles?")
                                      : held + tr(". Close it before stopping?"),
                        QMessageBox::NoButton, this);
        auto* flat = box.addButton(tr("Flatten and stop"), QMessageBox::AcceptRole);
        auto* keep = box.addButton(tr("Stop, keep position"), QMessageBox::DestructiveRole);
        box.addButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() == flat)
            exec_->flatten();
        else if (box.clickedButton() != keep)
            return;
    }
    // From here on the strategy's events (still arriving until its process exits) send nothing.
    stopping_ = true;
    if (broker_run_)
        exec_->halt(tr("run stopped"));
    client_->stop_live();
    live_btn_->setText(tr("Stopping…"));
    live_btn_->setEnabled(false); // until the strategy process has exited (on_live_finished)
    log(tr("Stopping live session…"));
}

void QuantStudioScreen::reload_exec_accounts() {
    if (!exec_account_)
        return;
    const QString keep = exec_account_->currentData().toString();
    QSignalBlocker block(exec_account_);
    exec_account_->clear();
    exec_account_->addItem(tr("Local simulation (no broker)"), QString());
    for (const auto& a : services::QsBrokerExecutor::accounts()) {
        exec_account_->addItem(a.label, a.id);
        const int i = exec_account_->count() - 1;
        exec_account_->setItemData(i, a.live, Qt::UserRole + 1);
        exec_account_->setItemData(i, a.exchanges, Qt::UserRole + 2);
        exec_account_->setItemData(i, a.default_exchange, Qt::UserRole + 3);
        exec_account_->setItemData(i, a.broker_id, Qt::UserRole + 4);
        if (a.live)
            exec_account_->setItemData(i, QColor(ui::colors::NEGATIVE), Qt::ForegroundRole);
    }
    const int k = exec_account_->findData(keep);
    exec_account_->setCurrentIndex(k >= 0 ? k : 0);
    block.unblock();
    on_exec_account_changed();
}

void QuantStudioScreen::on_exec_account_changed() {
    const bool broker = !exec_account_->currentData().toString().isEmpty();
    for (QWidget* w : std::initializer_list<QWidget*>{exec_symbol_, exec_exchange_, exec_product_, exec_max_pos_,
                                                      exec_max_orders_, exec_fractional_})
        w->setEnabled(broker);
    const QString typed = exec_exchange_->currentText();
    exec_exchange_->clear();
    exec_exchange_->addItems(exec_account_->currentData(Qt::UserRole + 2).toStringList());
    const QString def = exec_account_->currentData(Qt::UserRole + 3).toString();
    exec_exchange_->setCurrentText(!typed.isEmpty() && exec_exchange_->findText(typed) >= 0 ? typed : def);
    update_exec_status();
}

void QuantStudioScreen::update_exec_status() {
    if (!exec_status_)
        return;
    const bool running = client_->live_running();
    if (!exec_->armed() || (!running && !exec_->halted() && exec_->executed() == 0)) {
        exec_status_->setText(exec_account_->currentData().toString().isEmpty()
                                  ? tr("Execution: local simulation, no orders leave this process.")
                                  : tr("Execution: %1 (armed when you Go live).").arg(exec_account_->currentText()));
        flatten_btn_->setEnabled(false);
        exec_status_->setProperty("state", QStringLiteral("idle"));
    } else {
        const auto& c = exec_->config();
        exec_status_->setText(tr("%1%2 · %3 · run position %4 · strategy wants %5%6")
                                  .arg(exec_->is_live_account() ? tr("LIVE ") : tr("PAPER "), exec_account_->currentText(),
                                       c.symbol, QString::number(exec_->executed(), 'g', 10),
                                       QString::number(exec_->target(), 'g', 10),
                                       exec_->halted() ? tr(" · HALTED") : QString()));
        flatten_btn_->setEnabled(std::abs(exec_->executed()) > 0);
        exec_status_->setProperty("state", exec_->halted() ? QStringLiteral("halted")
                                                           : (exec_->is_live_account() ? QStringLiteral("live")
                                                                                       : QStringLiteral("paper")));
    }
    exec_status_->style()->unpolish(exec_status_);
    exec_status_->style()->polish(exec_status_);
}

void QuantStudioScreen::on_exec_order(const QJsonObject& ev) {
    // one row per order: a later status of the same order updates its row
    const QString key = ev.value("key").toString();
    int row = -1;
    for (int r = 0; r < live_orders_->rowCount() && !key.isEmpty(); ++r)
        if (auto* it = live_orders_->item(r, 0); it && it->data(Qt::UserRole).toString() == key) {
            row = r;
            break;
        }
    if (row < 0) {
        live_orders_->insertRow(0);
        row = 0;
    }
    int c = 0;
    auto* time = new QTableWidgetItem(ev.value("time").toString());
    time->setData(Qt::UserRole, key);
    live_orders_->setItem(row, c++, time);
    auto* side = new QTableWidgetItem(ev.value("side").toString());
    side->setForeground(ev.value("side").toString() == QLatin1String("buy") ? QColor(ui::colors::POSITIVE)
                                                                            : QColor(ui::colors::NEGATIVE));
    live_orders_->setItem(row, c++, side);
    live_orders_->setItem(row, c++, num_item(ev.value("qty"), 4));
    const QString status = ev.value("status").toString();
    auto* st = new QTableWidgetItem(status);
    if (status == tr("filled"))
        st->setForeground(QColor(ui::colors::POSITIVE));
    else if (status == tr("rejected") || status == tr("dead") || status == tr("unconfirmed") ||
             status == tr("not approved") || status == tr("not queued"))
        st->setForeground(QColor(ui::colors::NEGATIVE));
    live_orders_->setItem(row, c++, st);
    live_orders_->setItem(row, c++, ev.value("price").toDouble() > 0 ? num_item(ev.value("price"), 5)
                                                                    : new QTableWidgetItem(QStringLiteral("—")));
    live_orders_->setItem(row, c++, new QTableWidgetItem(ev.value("order_id").toString()));
    live_orders_->setItem(row, c++, new QTableWidgetItem(ev.value("note").toString()));
    if (live_orders_->rowCount() > 500)
        live_orders_->setRowCount(500);
}

void QuantStudioScreen::refresh_live_chart() {
    live_chart_->set_time(live_t_);
    live_chart_->set_ohlc(live_o_, live_h_, live_l_, live_c_);
    QsChart::Pane price;
    price.title = symbol_->text() + QStringLiteral(" ") + timeframe_->currentText();
    price.candles = true;
    price.weight = 3;
    QsChart::Pane osc;
    osc.title = tr("Indicators");
    int colour = 0;
    for (auto it = live_ind_.begin(); it != live_ind_.end(); ++it) {
        // price-pane indicators (the engine's overlay flag); oscillators share one pane
        if (live_overlays_.contains(it.key()))
            price.lines.push_back({it.key(), it.value(), ui::colors::chart_color(colour), false, false});
        else
            osc.lines.push_back({it.key(), it.value(), ui::colors::chart_color(colour), false, false});
        ++colour;
    }
    QsChart::Pane eq;
    eq.title = broker_run_ ? tr("Shadow equity (strategy's own account)") : tr("Paper equity");
    eq.lines.push_back({tr("Equity"), live_equity_, ui::colors::AMBER, false, false});
    QVector<QsChart::Pane> panes{price};
    if (!osc.lines.isEmpty())
        panes.push_back(osc);
    panes.push_back(eq);
    live_chart_->set_panes(panes);
}

void QuantStudioScreen::on_live_event(const QJsonObject& ev) {
    const QString type = ev.value("type").toString();
    if (type == QLatin1String("target")) {
        // broker mode: the strategy's new wanted position (ignored once Stop was pressed)
        if (broker_run_ && !stopping_)
            exec_->on_target(ev.value("qty").toDouble(), ev.value("price").toDouble(), ev.value("reason").toString());
        update_exec_status();
    } else if (type == QLatin1String("tick")) {
        exec_->set_reference_price(ev.value("price").toDouble());
        live_quote_->setText(tr("%1  %2   %3").arg(symbol_->text(), num(ev.value("price"), 5),
                                                  ev.value("ts").toString().left(19)));
    } else if (type == QLatin1String("bar")) {
        const QJsonObject b = ev.value("bar").toObject();
        live_t_.push_back(parse_ts_ms(b.value("ts").toString()));
        live_o_.push_back(b.value("open").toDouble(kNaN));
        live_h_.push_back(b.value("high").toDouble(kNaN));
        live_l_.push_back(b.value("low").toDouble(kNaN));
        live_c_.push_back(b.value("close").toDouble(kNaN));
        live_overlays_.clear();
        for (const auto& o : ev.value("overlays").toArray())
            live_overlays_ << o.toString();
        const QJsonObject inds = ev.value("indicators").toObject();
        for (auto it = inds.begin(); it != inds.end(); ++it) {
            auto& v = live_ind_[it.key()];
            while (v.size() < live_t_.size() - 1)
                v.push_back(kNaN);
            v.push_back(it.value().toDouble(kNaN));
        }
        if (live_t_.size() > kLiveMaxBars) {
            const int drop = int(live_t_.size()) - kLiveMaxBars;
            live_t_.remove(0, drop);
            live_o_.remove(0, drop);
            live_h_.remove(0, drop);
            live_l_.remove(0, drop);
            live_c_.remove(0, drop);
            for (auto& v : live_ind_)
                v.remove(0, std::min<int>(drop, int(v.size())));
            live_equity_.remove(0, std::min<int>(drop, int(live_equity_.size())));
        }
        refresh_live_chart();
    } else if (type == QLatin1String("account")) {
        const double eqv = ev.value("equity").toDouble(kNaN);
        while (live_equity_.size() < live_t_.size() - 1)
            live_equity_.push_back(kNaN);
        live_equity_.push_back(eqv);
        refresh_live_chart();
        const QJsonObject pos = ev.value("position").toObject();
        live_account_->setText(tr("Equity %1 · position %2 @ %3 · realised P&L %4 · %5 trades")
                                   .arg(num(ev.value("equity")), num(pos.value("qty"), 4), num(pos.value("avg_price"), 4),
                                        num(ev.value("realized_pnl")), num(ev.value("trades"), 0)));
    } else if (type == QLatin1String("fill")) {
        live_fills_->insertRow(0);
        int c = 0;
        live_fills_->setItem(0, c++, new QTableWidgetItem(ev.value("ts").toString().left(19)));
        auto* side = new QTableWidgetItem(ev.value("side").toString());
        side->setForeground(ev.value("side").toString() == QLatin1String("buy") ? QColor(ui::colors::POSITIVE)
                                                                                : QColor(ui::colors::NEGATIVE));
        live_fills_->setItem(0, c++, side);
        live_fills_->setItem(0, c++, num_item(ev.value("qty"), 4));
        live_fills_->setItem(0, c++, num_item(ev.value("price"), 5));
        live_fills_->setItem(0, c++, num_item(ev.value("commission"), 2));
        live_fills_->setItem(0, c++, new QTableWidgetItem(ev.value("reason").toString()));
        log(tr("%1 %2 %3 @ %4 (%5)").arg(broker_run_ ? tr("SHADOW") : tr("PAPER"),ev.value("side").toString(), num(ev.value("qty"), 4),
                                            num(ev.value("price"), 5), ev.value("reason").toString()));
    } else if (type == QLatin1String("trade")) {
        log(tr("%1 trade closed: %2 P&L %3 (%4%)")
                .arg(broker_run_ ? tr("SHADOW") : tr("PAPER"), ev.value("side").toString(), num(ev.value("pnl")), num(ev.value("return_pct"))));
    } else if (type == QLatin1String("log")) {
        log(QStringLiteral("%1  %2").arg(ev.value("ts").toString(), ev.value("msg").toString()));
    } else if (type == QLatin1String("status")) {
        live_quote_->setText(ev.value("msg").toString());
        log(ev.value("msg").toString());
    } else if (type == QLatin1String("error")) {
        show_error(ev.value("msg").toString());
    } else if (type == QLatin1String("stderr")) {
        const QString msg = ev.value("msg").toString();
        if (!msg.trimmed().isEmpty())
            log(msg);
    } else if (type == QLatin1String("stopped")) {
        log(tr("Live session ended: %1").arg(ev.value("reason").toString()));
    }
}

void QuantStudioScreen::on_live_finished(const QString& reason) {
    live_btn_->setText(tr("● Go live"));
    live_btn_->setEnabled(true);
    exec_account_->setEnabled(true);
    live_quote_->setText(tr("Stopped (%1).").arg(reason.left(200)));
    // A pending Flatten keeps going: halted executors still finish closing the run's position.
    if (broker_run_)
        exec_->stop();
    update_exec_status();
    if (reason != QLatin1String("stopped") && reason != QLatin1String("finished"))
        show_error(reason);
}

} // namespace fincept::screens
