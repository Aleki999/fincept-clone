// QuantStudioScreen — layout, workspace files, editor tabs and the parameter panel.
// Runs and result rendering are in QuantStudioScreen_Run.cpp.

#include "screens/quant_studio/QuantStudioScreen.h"

#include "screens/quant_studio/QsChart.h"
#include "screens/quant_studio/QsCodeEditor.h"
#include "services/quant_studio/QsBrokerExecutor.h"
#include "services/quant_studio/QuantStudioClient.h"
#include "ui/theme/Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QShortcut>
#include <QShowEvent>
#include <QSpinBox>
#include <QSplitter>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace fincept::screens {

using quant_studio::QsChart;
using quant_studio::QsCodeEditor;
using quant_studio::QsHistogram;

namespace {

constexpr int kPathRole = Qt::UserRole + 1;
constexpr int kKindRole = Qt::UserRole + 2; // "strategy" | "indicator" | "data"

const char* kStrategySkeleton = R"PY("""%1: describe the idea in one line."""
from quant_studio import Strategy, ta


class %2(Strategy):
    # every entry here shows in the Parameters panel and can be swept
    params = {"length": 20}

    def init(self):
        # declare indicators once; they are plotted on the chart
        self.ma = self.I(ta.ema, self.data.close, self.p.length)

    def next(self):
        # runs after each bar closes; orders fill at the next bar's open
        # self.close[0] is this bar, self.close[1] the bar before
        if self.position.is_flat and self.close > self.ma:
            self.buy()                       # all equity; or size=, pct=, sl=, tp=
        elif self.position.is_long and self.close < self.ma:
            self.exit()
)PY";

const char* kIndicatorSkeleton = R"PY("""%1: a custom indicator.

Saved indicators load into every strategy as ta.%1(...) and can be
previewed on the chart with Run (Ctrl+Enter).
"""
from quant_studio import indicator, ta


@indicator("%1", overlay=False, inputs=("close",))
def %1(close, length=14):
    """One-line description shown in the indicator list."""
    return (close - ta.sma(close, length)) / ta.stdev(close, length)
)PY";

QString class_name_from(const QString& stem) {
    QString out;
    bool up = true;
    for (const QChar c : stem) {
        if (c.isLetterOrNumber()) {
            out += up ? c.toUpper() : c;
            up = false;
        } else {
            up = true;
        }
    }
    if (out.isEmpty() || out.at(0).isDigit())
        out.prepend(QStringLiteral("S"));
    return out;
}

QPushButton* make_button(const QString& text, const QString& tip, QWidget* parent, bool accent = false) {
    auto* b = new QPushButton(text, parent);
    b->setToolTip(tip);
    b->setCursor(Qt::PointingHandCursor);
    b->setProperty("qsAccent", accent);
    return b;
}

QLabel* small_label(const QString& text, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    l->setProperty("qsDim", true);
    return l;
}

} // namespace

QuantStudioScreen::QuantStudioScreen(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("QuantStudioScreen"));
    client_ = new services::QuantStudioClient(this);
    exec_ = new services::QsBrokerExecutor(this);
    build_ui();
    connect(exec_, &services::QsBrokerExecutor::log, this, [this](const QString& m, bool err) { log(m, err); });
    connect(exec_, &services::QsBrokerExecutor::order_event, this, &QuantStudioScreen::on_exec_order);
    connect(exec_, &services::QsBrokerExecutor::position_changed, this, [this](double, double) { update_exec_status(); });
    connect(exec_, &services::QsBrokerExecutor::halted_changed, this, [this](bool, const QString&) { update_exec_status(); });
    apply_styles();
    connect(&ui::ThemeManager::instance(), &ui::ThemeManager::theme_changed, this, [this] { apply_styles(); });
}

QuantStudioScreen::~QuantStudioScreen() {
    if (job_token_)
        job_token_->store(true);
    if (client_)
        client_->stop_live();
    if (exec_)
        exec_->stop(); // rejects an order still waiting for approval
}

// ── layout ───────────────────────────────────────────────────────────────────

void QuantStudioScreen::build_ui() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    root->addWidget(build_toolbar());

    main_split_ = new QSplitter(Qt::Horizontal, this);
    main_split_->setChildrenCollapsible(false);
    main_split_->addWidget(build_workspace_panel());

    centre_split_ = new QSplitter(Qt::Vertical, main_split_);
    centre_split_->setChildrenCollapsible(false);
    editors_ = new QTabWidget(centre_split_);
    editors_->setTabsClosable(true);
    editors_->setMovable(true);
    editors_->setDocumentMode(true);
    connect(editors_, &QTabWidget::currentChanged, this, &QuantStudioScreen::on_tab_changed);
    connect(editors_, &QTabWidget::tabCloseRequested, this, [this](int i) { close_tab(i); });
    centre_split_->addWidget(editors_);
    centre_split_->addWidget(build_results());
    centre_split_->setStretchFactor(0, 5);
    centre_split_->setStretchFactor(1, 6);
    centre_split_->setSizes({420, 520});
    main_split_->addWidget(centre_split_);
    main_split_->addWidget(build_params_panel());
    main_split_->setStretchFactor(0, 0);
    main_split_->setStretchFactor(1, 1);
    main_split_->setStretchFactor(2, 0);
    main_split_->setSizes({240, 900, 310});
    root->addWidget(main_split_, 1);

    auto* save = new QShortcut(QKeySequence::Save, this);
    save->setContext(Qt::WidgetWithChildrenShortcut);
    connect(save, &QShortcut::activated, this, [this] { save_current(); });
    auto* run = new QShortcut(QKeySequence(Qt::Key_F5), this);
    run->setContext(Qt::WidgetWithChildrenShortcut);
    connect(run, &QShortcut::activated, this, &QuantStudioScreen::run_primary);
}

QWidget* QuantStudioScreen::build_toolbar() {
    auto* bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("qsToolbar"));
    auto* v = new QVBoxLayout(bar);
    v->setContentsMargins(10, 6, 10, 6);
    v->setSpacing(6);

    // row 1: data + costs
    auto* r1 = new QHBoxLayout;
    r1->setSpacing(6);
    auto* title = new QLabel(tr("QUANT STUDIO"), bar);
    title->setObjectName(QStringLiteral("qsTitle"));
    r1->addWidget(title);
    r1->addSpacing(10);

    source_ = new QComboBox(bar);
    source_->addItem(tr("Synthetic (offline)"), QStringLiteral("synthetic"));
    source_->addItem(tr("Local data library"), QStringLiteral("csv"));
    source_->addItem(tr("Yahoo Finance"), QStringLiteral("yahoo"));
    source_->addItem(tr("LSE Data"), QStringLiteral("lse"));
    source_->addItem(tr("Interactive Brokers"), QStringLiteral("ibkr"));
    source_->setItemData(source_->count() - 1,
                         tr("Real-time and historical prices from IBKR's Client Portal Gateway on this computer "
                            "(log in to it first). Symbols: RY.TO, TSX:RY, or RY with the Exchange under LIVE "
                            "EXECUTION."),
                         Qt::ToolTipRole);
    source_->setToolTip(tr("Where bars come from. LSE Data needs an LSE_API_KEY in Settings › Credentials."));
    r1->addWidget(small_label(tr("Source"), bar));
    r1->addWidget(source_);

    symbol_ = new QLineEdit(QStringLiteral("DEMO"), bar);
    symbol_->setPlaceholderText(tr("Symbol"));
    symbol_->setMaximumWidth(130);
    symbol_->setToolTip(tr("Ticker as the source spells it: AAPL, EUR_USD, BTCUSDT, ESZ6, BTC-USD (Yahoo)…"));
    r1->addWidget(small_label(tr("Symbol"), bar));
    r1->addWidget(symbol_);

    timeframe_ = new QComboBox(bar);
    for (const char* tf : {"1m", "5m", "15m", "30m", "1h", "4h", "1d", "1w"})
        timeframe_->addItem(QString::fromLatin1(tf));
    timeframe_->setCurrentText(QStringLiteral("1d"));
    r1->addWidget(timeframe_);

    start_ = new QLineEdit(bar);
    start_->setPlaceholderText(tr("start yyyy-mm-dd"));
    start_->setMaximumWidth(110);
    end_ = new QLineEdit(bar);
    end_->setPlaceholderText(tr("end"));
    end_->setMaximumWidth(110);
    r1->addWidget(start_);
    r1->addWidget(end_);
    r1->addSpacing(10);

    capital_ = new QDoubleSpinBox(bar);
    capital_->setRange(100, 1e12);
    capital_->setDecimals(0);
    capital_->setValue(100000);
    capital_->setGroupSeparatorShown(true);
    r1->addWidget(small_label(tr("Capital"), bar));
    r1->addWidget(capital_);

    commission_bps_ = new QDoubleSpinBox(bar);
    commission_bps_->setRange(0, 500);
    commission_bps_->setDecimals(2);
    commission_bps_->setValue(5);
    commission_bps_->setSuffix(QStringLiteral(" bps"));
    commission_bps_->setToolTip(tr("Commission per fill, basis points of notional"));
    r1->addWidget(small_label(tr("Comm"), bar));
    r1->addWidget(commission_bps_);

    slippage_bps_ = new QDoubleSpinBox(bar);
    slippage_bps_->setRange(0, 500);
    slippage_bps_->setDecimals(2);
    slippage_bps_->setValue(1);
    slippage_bps_->setSuffix(QStringLiteral(" bps"));
    slippage_bps_->setToolTip(tr("Adverse price move per fill, basis points"));
    r1->addWidget(small_label(tr("Slip"), bar));
    r1->addWidget(slippage_bps_);

    allow_short_ = new QCheckBox(tr("Shorts"), bar);
    allow_short_->setChecked(true);
    r1->addWidget(allow_short_);
    r1->addStretch(1);
    v->addLayout(r1);

    // row 2: actions
    auto* r2 = new QHBoxLayout;
    r2->setSpacing(6);
    run_btn_ = make_button(tr("▶ Run"), tr("Backtest the open strategy, or preview the open indicator (Ctrl+Enter / F5)"),
                           bar, true);
    opt_btn_ = make_button(tr("Optimize"), tr("Sweep the parameter ranges in the Parameters panel"), bar);
    wf_btn_ = make_button(tr("Walk-forward"), tr("Optimise in-sample, test out-of-sample, fold by fold"), bar);
    mc_btn_ = make_button(tr("Monte Carlo"), tr("Resample the backtest's trades to see the spread of outcomes"), bar);
    fwd_btn_ = make_button(tr("Forward test"),
                           tr("Paper trade the strategy on every bar that completes from today: nothing has to stay "
                              "running, each update replays the new bars"),
                           bar);
    {
        auto* m = new QMenu(fwd_btn_);
        m->addAction(tr("Update / start forward test"), this, &QuantStudioScreen::run_forward);
        m->addAction(tr("Start over with the current code…"), this, [this] { start_forward(true); });
        m->addSeparator();
        m->addAction(tr("Delete forward test…"), this, &QuantStudioScreen::delete_forward);
        fwd_btn_->setMenu(m);
    }
    live_btn_ = make_button(tr("● Go live"), tr("Run the strategy on the live feed; orders go where LIVE EXECUTION says"), bar);
    cancel_btn_ = make_button(tr("Cancel"), tr("Stop the running job"), bar);
    cancel_btn_->setEnabled(false);
    auto* import_btn = make_button(tr("Import data"), tr("Download the source/symbol/timeframe/range above into the local data library"), bar);
    for (auto* b : {run_btn_, opt_btn_, wf_btn_, mc_btn_, fwd_btn_, live_btn_, cancel_btn_, import_btn})
        r2->addWidget(b);
    connect(run_btn_, &QPushButton::clicked, this, &QuantStudioScreen::run_primary);
    connect(opt_btn_, &QPushButton::clicked, this, &QuantStudioScreen::run_optimize);
    connect(wf_btn_, &QPushButton::clicked, this, &QuantStudioScreen::run_walkforward);
    connect(mc_btn_, &QPushButton::clicked, this, &QuantStudioScreen::run_montecarlo);
    connect(live_btn_, &QPushButton::clicked, this, &QuantStudioScreen::toggle_live);
    connect(cancel_btn_, &QPushButton::clicked, this, &QuantStudioScreen::cancel_job);
    connect(import_btn, &QPushButton::clicked, this, &QuantStudioScreen::import_data);

    progress_ = new QProgressBar(bar);
    progress_->setMaximumWidth(160);
    progress_->setTextVisible(false);
    progress_->setFixedHeight(6);
    progress_->hide();
    r2->addSpacing(8);
    r2->addWidget(progress_);
    status_ = new QLabel(bar);
    status_->setProperty("qsDim", true);
    r2->addWidget(status_, 1);
    v->addLayout(r2);
    return bar;
}

QWidget* QuantStudioScreen::build_workspace_panel() {
    auto* w = new QWidget(this);
    w->setObjectName(QStringLiteral("qsSide"));
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(6, 6, 6, 6);
    v->setSpacing(6);
    auto* title_row = new QHBoxLayout;
    auto* lbl = new QLabel(tr("WORKSPACE"), w);
    lbl->setObjectName(QStringLiteral("qsSection"));
    title_row->addWidget(lbl);
    title_row->addStretch(1);
    v->addLayout(title_row);
    auto* head = new QHBoxLayout;
    auto* new_strat = new QToolButton(w);
    new_strat->setText(tr("+ Strategy"));
    new_strat->setToolTip(tr("New strategy file"));
    auto* new_ind = new QToolButton(w);
    new_ind->setText(tr("+ Indicator"));
    new_ind->setToolTip(tr("New custom indicator file"));
    auto* refresh = new QToolButton(w);
    refresh->setText(QStringLiteral("⟳"));
    refresh->setToolTip(tr("Reload the workspace and the indicator list"));
    new_strat->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    new_ind->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    head->addWidget(new_strat, 1);
    head->addWidget(new_ind, 1);
    title_row->addWidget(refresh);
    v->addLayout(head);
    connect(new_strat, &QToolButton::clicked, this, [this] { new_file(false); });
    connect(new_ind, &QToolButton::clicked, this, [this] { new_file(true); });
    connect(refresh, &QToolButton::clicked, this, [this] {
        workspace_loaded_ = false;
        load_workspace();
    });

    files_ = new QTreeWidget(w);
    files_->setHeaderHidden(true);
    files_->setRootIsDecorated(true);
    files_->setIndentation(12);
    connect(files_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* it, int) {
        const QString kind = it->data(0, kKindRole).toString();
        const QString path = it->data(0, kPathRole).toString();
        if (kind == QLatin1String("data")) {
            // "AAPL_1d.csv" -> symbol AAPL, timeframe 1d, source = library
            const QString stem = QFileInfo(path).completeBaseName();
            const int us = int(stem.lastIndexOf(QLatin1Char('_')));
            const QString tf = us > 0 ? stem.mid(us + 1) : QString();
            if (timeframe_->findText(tf) >= 0) {
                symbol_->setText(stem.left(us));
                timeframe_->setCurrentText(tf);
            } else {
                symbol_->setText(stem);
            }
            source_->setCurrentIndex(source_->findData(QStringLiteral("csv")));
            log(tr("Using %1 from the data library").arg(QFileInfo(path).fileName()));
        } else if (!path.isEmpty()) {
            open_file(path);
        }
    });
    v->addWidget(files_, 1);

    auto* hint = new QLabel(tr("Double-click a file to open it. Data files set the source to the local library."), w);
    hint->setWordWrap(true);
    hint->setProperty("qsDim", true);
    v->addWidget(hint);
    w->setMinimumWidth(200);
    return w;
}

QWidget* QuantStudioScreen::build_params_panel() {
    auto* w = new QWidget(this);
    w->setObjectName(QStringLiteral("qsSide"));
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(6, 6, 6, 6);
    v->setSpacing(6);
    params_title_ = new QLabel(tr("PARAMETERS"), w);
    params_title_->setObjectName(QStringLiteral("qsSection"));
    v->addWidget(params_title_);

    params_ = new QTableWidget(0, 3, w);
    params_->setHorizontalHeaderLabels({tr("Param"), tr("Value"), tr("Sweep")});
    params_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    params_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    params_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    params_->verticalHeader()->hide();
    params_->setToolTip(tr("Value: used by Run and Live.\nSweep: '5:50:5' (start:stop:step) or '10,20,50' — used by "
                           "Optimize and Walk-forward. Empty = keep the value."));
    v->addWidget(params_, 1);
    auto* reset = new QToolButton(w);
    reset->setText(tr("Reset to code defaults"));
    connect(reset, &QToolButton::clicked, this, [this] {
        param_values_by_file_.remove(params_file_);
        param_ranges_by_file_.remove(params_file_);
        params_file_.clear();
        inspect_current();
    });
    v->addWidget(reset);

    auto* robust = new QLabel(tr("ROBUSTNESS"), w);
    robust->setObjectName(QStringLiteral("qsSection"));
    v->addWidget(robust);
    auto* form = new QFormLayout;
    form->setContentsMargins(0, 0, 0, 0);
    form->setLabelAlignment(Qt::AlignLeft);
    objective_ = new QComboBox(w);
    for (const char* o : {"sharpe", "sortino", "total_return", "cagr", "calmar", "profit_factor", "return_over_dd"})
        objective_->addItem(QString::fromLatin1(o));
    form->addRow(small_label(tr("Objective"), w), objective_);
    folds_ = new QSpinBox(w);
    folds_->setRange(2, 20);
    folds_->setValue(5);
    form->addRow(small_label(tr("WF folds"), w), folds_);
    anchored_ = new QCheckBox(tr("Anchored in-sample"), w);
    form->addRow(QString(), anchored_);
    mc_runs_ = new QSpinBox(w);
    mc_runs_->setRange(100, 20000);
    mc_runs_->setSingleStep(500);
    mc_runs_->setValue(1000);
    form->addRow(small_label(tr("MC runs"), w), mc_runs_);
    mc_method_ = new QComboBox(w);
    mc_method_->addItem(tr("Bootstrap trades"), QStringLiteral("bootstrap"));
    mc_method_->addItem(tr("Shuffle order"), QStringLiteral("shuffle"));
    form->addRow(small_label(tr("MC method"), w), mc_method_);
    v->addLayout(form);

    auto* exec = new QLabel(tr("LIVE EXECUTION"), w);
    exec->setObjectName(QStringLiteral("qsSection"));
    v->addWidget(exec);
    auto* ef = new QFormLayout;
    ef->setContentsMargins(0, 0, 0, 0);
    ef->setLabelAlignment(Qt::AlignLeft);
    exec_account_ = new QComboBox(w);
    exec_account_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    exec_account_->setMinimumContentsLength(12);
    exec_account_->setToolTip(tr("Where Go live sends orders. Local simulation never leaves this process; a broker "
                                 "account (PAPER or LIVE, as set in Accounts) gets real orders through the terminal's "
                                 "order path, approvals and risk checks."));
    ef->addRow(small_label(tr("Account"), w), exec_account_);
    exec_symbol_ = new QLineEdit(w);
    exec_symbol_->setPlaceholderText(tr("same as data symbol"));
    exec_symbol_->setToolTip(tr("The broker's symbol for the instrument, when it differs from the data feed's."));
    ef->addRow(small_label(tr("Broker sym"), w), exec_symbol_);
    exec_exchange_ = new QComboBox(w);
    exec_exchange_->setEditable(true);
    ef->addRow(small_label(tr("Exchange"), w), exec_exchange_);
    exec_product_ = new QComboBox(w);
    exec_product_->addItem(tr("Intraday"), int(trading::ProductType::Intraday));
    exec_product_->addItem(tr("Delivery"), int(trading::ProductType::Delivery));
    exec_product_->addItem(tr("Margin"), int(trading::ProductType::Margin));
    exec_product_->addItem(tr("MTF"), int(trading::ProductType::MTF));
    ef->addRow(small_label(tr("Product"), w), exec_product_);
    exec_max_pos_ = new QDoubleSpinBox(w);
    exec_max_pos_->setRange(0, 1e9);
    exec_max_pos_->setDecimals(4);
    exec_max_pos_->setValue(0);
    exec_max_pos_->setSpecialValueText(tr("required"));
    exec_max_pos_->setToolTip(tr("The most units this run may hold at the broker, long or short. The strategy's own "
                                 "sizing (from Capital) is capped to it."));
    ef->addRow(small_label(tr("Max pos"), w), exec_max_pos_);
    exec_max_orders_ = new QSpinBox(w);
    exec_max_orders_->setRange(1, 10000);
    exec_max_orders_->setValue(50);
    exec_max_orders_->setToolTip(tr("Execution halts after this many orders in one run."));
    ef->addRow(small_label(tr("Max orders"), w), exec_max_orders_);
    exec_fractional_ = new QCheckBox(tr("Fractional qty"), w);
    exec_fractional_->setToolTip(tr("Only if the broker accepts fractional orders for this instrument."));
    ef->addRow(QString(), exec_fractional_);
    v->addLayout(ef);
    connect(exec_account_, &QComboBox::currentIndexChanged, this, [this](int) { on_exec_account_changed(); });
    reload_exec_accounts();
    w->setMinimumWidth(250);
    return w;
}

namespace {

QTableWidget* make_table(QWidget* parent, const QStringList& headers) {
    auto* t = new QTableWidget(0, int(headers.size()), parent);
    t->setHorizontalHeaderLabels(headers);
    t->verticalHeader()->hide();
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setAlternatingRowColors(true);
    t->setSortingEnabled(false);
    t->horizontalHeader()->setStretchLastSection(true);
    return t;
}

} // namespace

QWidget* QuantStudioScreen::build_results() {
    results_ = new QTabWidget(this);
    results_->setDocumentMode(true);

    // Overview
    auto* ov = new QWidget(results_);
    auto* ovl = new QVBoxLayout(ov);
    ovl->setContentsMargins(6, 6, 6, 6);
    headline_ = new QLabel(tr("Run a strategy to see results."), ov);
    headline_->setObjectName(QStringLiteral("qsHeadline"));
    headline_->setWordWrap(true);
    ovl->addWidget(headline_);
    auto* ov_split = new QSplitter(Qt::Horizontal, ov);
    stats_ = make_table(ov_split, {tr("Metric"), tr("Value"), tr("Metric"), tr("Value")});
    stats_->setAlternatingRowColors(false);
    stats_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    stats_->horizontalHeader()->setStretchLastSection(false);
    stats_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    equity_chart_ = new QsChart(ov_split);
    ov_split->addWidget(stats_);
    ov_split->addWidget(equity_chart_);
    ov_split->setSizes({470, 600});
    ovl->addWidget(ov_split, 1);
    results_->addTab(ov, tr("Overview"));

    // Chart
    price_chart_ = new QsChart(results_);
    results_->addTab(price_chart_, tr("Chart"));

    // Trades
    trades_ = make_table(results_, {tr("#"), tr("Side"), tr("Entry"), tr("Exit"), tr("Qty"), tr("Entry px"),
                                    tr("Exit px"), tr("P&L"), tr("Return %"), tr("Bars"), tr("Exit reason"),
                                    tr("MAE %"), tr("MFE %")});
    trades_->setSortingEnabled(true);
    results_->addTab(trades_, tr("Trades"));

    // Optimize
    auto* opt = new QWidget(results_);
    auto* optl = new QVBoxLayout(opt);
    optl->setContentsMargins(6, 6, 6, 6);
    opt_summary_ = new QLabel(tr("Set sweep ranges in the Parameters panel, then press Optimize."), opt);
    opt_summary_->setWordWrap(true);
    optl->addWidget(opt_summary_);
    opt_table_ = make_table(opt, {});
    opt_table_->setSortingEnabled(true);
    optl->addWidget(opt_table_, 1);
    auto* apply_best = new QPushButton(tr("Use selected row's parameters"), opt);
    connect(apply_best, &QPushButton::clicked, this, [this] {
        const int row = opt_table_->currentRow();
        if (row < 0)
            return;
        const QJsonObject p = opt_table_->item(row, 0)->data(Qt::UserRole).toJsonObject();
        for (int r = 0; r < params_->rowCount(); ++r) {
            const QString name = params_->item(r, 0)->text();
            if (p.contains(name))
                params_->item(r, 1)->setText(QString::fromUtf8(QJsonDocument(QJsonArray{p.value(name)})
                                                                   .toJson(QJsonDocument::Compact))
                                                 .mid(1)
                                                 .chopped(1));
        }
        stash_params();
        log(tr("Parameters set from the optimisation row."));
    });
    optl->addWidget(apply_best, 0, Qt::AlignLeft);
    results_->addTab(opt, tr("Optimize"));

    // Walk-forward
    auto* wf = new QWidget(results_);
    auto* wfl = new QVBoxLayout(wf);
    wfl->setContentsMargins(6, 6, 6, 6);
    wf_summary_ = new QLabel(tr("Walk-forward splits the history into folds: optimise on each in-sample part, "
                                "then trade the next unseen slice."),
                             wf);
    wf_summary_->setWordWrap(true);
    wfl->addWidget(wf_summary_);
    auto* wf_split = new QSplitter(Qt::Vertical, wf);
    wf_table_ = make_table(wf_split, {tr("Fold"), tr("In-sample"), tr("Out-of-sample"), tr("Params"), tr("IS Sharpe"),
                                      tr("OOS return %"), tr("OOS Sharpe"), tr("OOS max DD %"), tr("OOS trades")});
    wf_chart_ = new QsChart(wf_split);
    wf_split->addWidget(wf_table_);
    wf_split->addWidget(wf_chart_);
    wfl->addWidget(wf_split, 1);
    results_->addTab(wf, tr("Walk-forward"));

    // Monte Carlo
    auto* mc = new QWidget(results_);
    auto* mcl = new QHBoxLayout(mc);
    mcl->setContentsMargins(6, 6, 6, 6);
    mc_table_ = make_table(mc, {tr("Statistic"), tr("Value")});
    mc_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    mc_table_->setMinimumWidth(380);
    mc_table_->setMaximumWidth(440);
    mc_hist_ = new QsHistogram(mc);
    mcl->addWidget(mc_table_);
    mcl->addWidget(mc_hist_, 1);
    results_->addTab(mc, tr("Monte Carlo"));

    // Live
    auto* live = new QWidget(results_);
    auto* livel = new QVBoxLayout(live);
    livel->setContentsMargins(6, 6, 6, 6);
    auto* lhead = new QHBoxLayout;
    live_quote_ = new QLabel(tr("Not running. Pick where orders go under LIVE EXECUTION, then Go live."), live);
    live_quote_->setObjectName(QStringLiteral("qsHeadline"));
    live_account_ = new QLabel(live);
    lhead->addWidget(live_quote_, 1);
    lhead->addWidget(live_account_);
    livel->addLayout(lhead);
    auto* ehead = new QHBoxLayout;
    exec_status_ = new QLabel(live);
    exec_status_->setObjectName(QStringLiteral("qsExecStatus"));
    flatten_btn_ = new QPushButton(tr("Flatten"), live);
    flatten_btn_->setObjectName(QStringLiteral("qsFlatten"));
    flatten_btn_->setToolTip(tr("Stop the strategy's orders and close the position this run opened at the broker "
                                "(not any position the account held before)."));
    flatten_btn_->setEnabled(false);
    connect(flatten_btn_, &QPushButton::clicked, this, [this] {
        exec_->flatten();
        update_exec_status();
    });
    ehead->addWidget(exec_status_, 1);
    ehead->addWidget(flatten_btn_);
    livel->addLayout(ehead);
    auto* lsplit = new QSplitter(Qt::Vertical, live);
    live_chart_ = new QsChart(lsplit);
    auto* tables = new QSplitter(Qt::Horizontal, lsplit);
    live_fills_ = make_table(tables, {tr("Time"), tr("Side"), tr("Qty"), tr("Price"), tr("Commission"), tr("Reason")});
    live_fills_->setToolTip(tr("The strategy's own fills (paper account, or the shadow account in broker mode)."));
    live_orders_ = make_table(tables, {tr("Time"), tr("Side"), tr("Qty"), tr("Status"), tr("Avg price"),
                                       tr("Order id"), tr("Note")});
    live_orders_->setToolTip(tr("Orders sent to the broker account, with the fills read back from it."));
    tables->addWidget(live_fills_);
    tables->addWidget(live_orders_);
    lsplit->addWidget(live_chart_);
    lsplit->addWidget(tables);
    lsplit->setSizes({400, 160});
    livel->addWidget(lsplit, 1);
    results_->addTab(live, tr("Live"));

    // Indicators
    ind_table_ = make_table(results_, {tr("Name"), tr("Pane"), tr("Inputs"), tr("Parameters"), tr("Source"),
                                       tr("Description")});
    ind_table_->setSortingEnabled(true);
    results_->addTab(ind_table_, tr("Indicators"));

    // Console
    console_ = new QPlainTextEdit(results_);
    console_->setReadOnly(true);
    console_->setMaximumBlockCount(5000);
    results_->addTab(console_, tr("Console"));
    return results_;
}

void QuantStudioScreen::apply_styles() {
    namespace c = ui::colors;
    const QString css = QStringLiteral(
                            "#QuantStudioScreen{background:%1;}"
                            "#qsToolbar{background:%2;border-bottom:1px solid %3;}"
                            "#qsSide{background:%2;}"
                            "#qsTitle{color:%4;font-weight:700;letter-spacing:1px;}"
                            "#qsSection{color:%5;font-weight:700;font-size:%9px;letter-spacing:1px;}"
                            "#qsHeadline{color:%6;font-weight:600;}"
                            "QLabel[qsDim=\"true\"]{color:%5;}"
                            "QPushButton{background:%7;color:%6;border:1px solid %3;padding:4px 10px;}"
                            "QPushButton:hover{background:%8;}"
                            "QPushButton:disabled{color:%5;}"
                            "QPushButton[qsAccent=\"true\"]{background:%4;color:%10;border:1px solid %4;font-weight:700;}"
                            "QToolButton{background:transparent;color:%6;border:1px solid %3;padding:2px 6px;}"
                            "QToolButton:hover{background:%8;}"
                            "QTreeWidget,QTableWidget,QPlainTextEdit{background:%1;color:%6;border:1px solid %3;"
                            "alternate-background-color:%2;gridline-color:%3;}"
                            "QHeaderView::section{background:%7;color:%5;border:none;border-right:1px solid %3;"
                            "padding:3px 6px;}"
                            "QLineEdit,QComboBox,QSpinBox,QDoubleSpinBox{background:%1;color:%6;border:1px solid %3;"
                            "padding:2px 4px;}"
                            "QProgressBar{background:%3;border:none;}QProgressBar::chunk{background:%4;}"
                            "QTabWidget::pane{border:none;}"
                            "QTabBar::tab{background:%2;color:%5;padding:5px 12px;border:none;}"
                            "QTabBar::tab:selected{color:%6;border-bottom:2px solid %4;}"
                            "QSplitter::handle{background:%3;}"
                            "#qsExecStatus{color:%5;}"
                            "#qsExecStatus[state=\"paper\"]{color:%4;font-weight:600;}"
                            "#qsExecStatus[state=\"live\"],#qsExecStatus[state=\"halted\"]{color:%11;font-weight:700;}"
                            "#qsFlatten:enabled{background:%11;color:%10;border:1px solid %11;font-weight:700;}")
                            .arg(c::BG_BASE(), c::BG_SURFACE(), c::BORDER_DIM(), c::AMBER(), c::TEXT_SECONDARY(),
                                 c::TEXT_PRIMARY(), c::BG_RAISED(), c::BG_HOVER())
                            .arg(ui::fonts::font_px(-3))
                            .arg(c::TEXT_ON_ACCENT(), c::NEGATIVE());
    setStyleSheet(css);
    for (int i = 0; i < editors_->count(); ++i)
        if (auto* ed = qobject_cast<QsCodeEditor*>(editors_->widget(i)))
            ed->refresh_theme();
    QFont mono = ui::fonts::font(-2);
    mono.setStyleHint(QFont::Monospace);
    console_->setFont(mono);
}

void QuantStudioScreen::changeEvent(QEvent* e) {
    QWidget::changeEvent(e);
    if (e->type() == QEvent::LanguageChange)
        status_->setText(QString());
}

void QuantStudioScreen::showEvent(QShowEvent* e) {
    QWidget::showEvent(e);
    if (!workspace_loaded_)
        load_workspace();
    if (!client_->live_running())
        reload_exec_accounts(); // accounts may have been added or switched to LIVE meanwhile
}

// ── workspace ────────────────────────────────────────────────────────────────

void QuantStudioScreen::load_workspace() {
    if (workspace_loading_)
        return;
    workspace_loading_ = true;
    status_->setText(tr("Loading workspace…"));
    client_->request(QJsonObject{{"cmd", "workspace"}},
                     [this](bool ok, const QJsonObject& res, const QString& err) {
                         workspace_loading_ = false;
                         if (!ok) {
                             status_->setText(tr("Quant Studio engine unavailable"));
                             show_error(err);
                             return;
                         }
                         workspace_loaded_ = true;
                         populate_workspace(res);
                         status_->setText(tr("Workspace: %1").arg(root_dir_));
                     },
                     {}, 60 * 1000);
}

void QuantStudioScreen::populate_workspace(const QJsonObject& ws) {
    root_dir_ = ws.value("root").toString();
    strategies_dir_ = ws.value("strategies_dir").toString();
    indicators_dir_ = ws.value("indicators_dir").toString();
    data_dir_ = ws.value("data_dir").toString();

    files_->clear();
    auto group = [this](const QString& title) {
        auto* it = new QTreeWidgetItem(files_, {title});
        QFont f = it->font(0);
        f.setBold(true);
        it->setFont(0, f);
        it->setFlags(Qt::ItemIsEnabled);
        it->setExpanded(true);
        return it;
    };
    auto* strats = group(tr("Strategies"));
    for (const auto& v : ws.value("strategies").toArray()) {
        auto* it = new QTreeWidgetItem(strats, {v.toString()});
        it->setData(0, kPathRole, QDir(strategies_dir_).filePath(v.toString()));
        it->setData(0, kKindRole, QStringLiteral("strategy"));
    }
    auto* inds = group(tr("Indicators"));
    for (const auto& v : ws.value("indicator_files").toArray()) {
        auto* it = new QTreeWidgetItem(inds, {v.toString()});
        it->setData(0, kPathRole, QDir(indicators_dir_).filePath(v.toString()));
        it->setData(0, kKindRole, QStringLiteral("indicator"));
    }
    auto* data = group(tr("Data library"));
    for (const auto& v : ws.value("library").toArray()) {
        const QJsonObject o = v.toObject();
        auto* it = new QTreeWidgetItem(data, {o.value("file").toString()});
        it->setData(0, kPathRole, QDir(data_dir_).filePath(o.value("file").toString()));
        it->setData(0, kKindRole, QStringLiteral("data"));
        it->setToolTip(0, tr("%1 KB, updated %2")
                              .arg(o.value("bytes").toDouble() / 1024.0, 0, 'f', 1)
                              .arg(o.value("modified").toString().left(16)));
    }
    strats->setExpanded(true);
    inds->setExpanded(true);
    data->setExpanded(true);

    objectives_.clear();
    for (const auto& v : ws.value("objectives").toArray())
        objectives_ << v.toString();
    if (!objectives_.isEmpty()) {
        const QString cur = objective_->currentText();
        objective_->clear();
        objective_->addItems(objectives_);
        if (objectives_.contains(cur))
            objective_->setCurrentText(cur);
    }
    render_indicator_registry(ws.value("indicators").toArray(), ws.value("indicator_errors").toArray());

    if (!pending_open_.isEmpty() && QFileInfo::exists(pending_open_)) {
        open_file(pending_open_);
        pending_open_.clear();
    } else if (editors_->count() == 0 && strats->childCount() > 0) {
        // open the moving-average template first: the shortest complete example
        QTreeWidgetItem* pick = strats->child(0);
        for (int i = 0; i < strats->childCount(); ++i)
            if (strats->child(i)->text(0) == QLatin1String("sma_cross.py"))
                pick = strats->child(i);
        open_file(pick->data(0, kPathRole).toString());
    }
}

QsCodeEditor* QuantStudioScreen::current_editor() const {
    return qobject_cast<QsCodeEditor*>(editors_->currentWidget());
}

QString QuantStudioScreen::current_path() const {
    auto* ed = current_editor();
    return ed ? ed->property("qsPath").toString() : QString();
}

bool QuantStudioScreen::current_is_indicator() const {
    const QString p = current_path();
    return !p.isEmpty() && !indicators_dir_.isEmpty() &&
           QFileInfo(p).absolutePath() == QFileInfo(indicators_dir_).absoluteFilePath();
}

void QuantStudioScreen::open_file(const QString& path) {
    for (int i = 0; i < editors_->count(); ++i) {
        if (editors_->widget(i)->property("qsPath").toString() == path) {
            editors_->setCurrentIndex(i);
            return;
        }
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        show_error(tr("Cannot open %1: %2").arg(path, f.errorString()));
        return;
    }
    auto* ed = new QsCodeEditor(editors_);
    ed->setPlainText(QString::fromUtf8(f.readAll()));
    ed->setProperty("qsPath", path);
    ed->document()->setModified(false);
    connect(ed, &QsCodeEditor::run_requested, this, &QuantStudioScreen::run_primary);
    connect(ed->document(), &QTextDocument::modificationChanged, this, [this, ed](bool m) { mark_dirty(ed, m); });
    const int idx = editors_->addTab(ed, QFileInfo(path).fileName());
    editors_->setTabToolTip(idx, path);
    editors_->setCurrentIndex(idx);
}

void QuantStudioScreen::mark_dirty(QsCodeEditor* ed, bool dirty) {
    const int idx = editors_->indexOf(ed);
    if (idx < 0)
        return;
    const QString name = QFileInfo(ed->property("qsPath").toString()).fileName();
    editors_->setTabText(idx, dirty ? name + QStringLiteral(" •") : name);
}

bool QuantStudioScreen::save_current() {
    auto* ed = current_editor();
    if (!ed)
        return false;
    const QString path = ed->property("qsPath").toString();
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        show_error(tr("Cannot save %1: %2").arg(path, f.errorString()));
        return false;
    }
    f.write(ed->toPlainText().toUtf8());
    if (!f.commit()) {
        show_error(tr("Cannot save %1: %2").arg(path, f.errorString()));
        return false;
    }
    ed->document()->setModified(false);
    status_->setText(tr("Saved %1").arg(QFileInfo(path).fileName()));
    if (current_is_indicator()) {
        // a new indicator should show in the registry and be usable right away
        workspace_loaded_ = false;
        load_workspace();
    }
    return true;
}

void QuantStudioScreen::save_all() {
    const int cur = editors_->currentIndex();
    for (int i = 0; i < editors_->count(); ++i) {
        auto* ed = qobject_cast<QsCodeEditor*>(editors_->widget(i));
        if (ed && ed->document()->isModified()) {
            editors_->setCurrentIndex(i);
            save_current();
        }
    }
    editors_->setCurrentIndex(cur);
}

bool QuantStudioScreen::close_tab(int index) {
    auto* ed = qobject_cast<QsCodeEditor*>(editors_->widget(index));
    if (!ed)
        return false;
    if (ed->document()->isModified()) {
        editors_->setCurrentIndex(index);
        const auto choice = QMessageBox::question(
            this, tr("Unsaved changes"),
            tr("Save changes to %1?").arg(QFileInfo(ed->property("qsPath").toString()).fileName()),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
        if (choice == QMessageBox::Cancel)
            return false;
        if (choice == QMessageBox::Save && !save_current())
            return false;
    }
    editors_->removeTab(index);
    ed->deleteLater();
    return true;
}

void QuantStudioScreen::new_file(bool indicator) {
    const QString dir = indicator ? indicators_dir_ : strategies_dir_;
    if (dir.isEmpty()) {
        show_error(tr("The workspace has not loaded yet."));
        return;
    }
    bool ok = false;
    QString name = QInputDialog::getText(this, indicator ? tr("New indicator") : tr("New strategy"),
                                         indicator ? tr("Indicator name (letters, digits, _):")
                                                   : tr("File name (letters, digits, _):"),
                                         QLineEdit::Normal, indicator ? QStringLiteral("my_indicator")
                                                                      : QStringLiteral("my_strategy"),
                                         &ok)
                       .trimmed();
    if (!ok || name.isEmpty())
        return;
    name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_]")), QStringLiteral("_"));
    if (name.at(0).isDigit())
        name.prepend(QLatin1Char('_'));
    name = name.toLower();
    const QString path = QDir(dir).filePath(name + QStringLiteral(".py"));
    if (QFileInfo::exists(path)) {
        open_file(path);
        return;
    }
    const QString body = indicator ? QString::fromUtf8(kIndicatorSkeleton).arg(name)
                                   : QString::fromUtf8(kStrategySkeleton).arg(name, class_name_from(name));
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        show_error(tr("Cannot create %1: %2").arg(path, f.errorString()));
        return;
    }
    f.write(body.toUtf8());
    if (!f.commit()) {
        show_error(tr("Cannot create %1").arg(path));
        return;
    }
    pending_open_ = path;
    workspace_loaded_ = false;
    load_workspace();
}

void QuantStudioScreen::on_tab_changed(int) {
    stash_params();
    const bool ind = current_is_indicator();
    opt_btn_->setEnabled(!ind);
    wf_btn_->setEnabled(!ind);
    mc_btn_->setEnabled(!ind);
    fwd_btn_->setEnabled(!ind);
    live_btn_->setEnabled(!ind || client_->live_running());
    run_btn_->setText(ind ? tr("▶ Preview") : tr("▶ Run"));
    if (ind) {
        params_->setRowCount(0);
        params_title_->setText(tr("PARAMETERS — indicator file"));
        params_file_.clear();
        return;
    }
    inspect_current();
}

// ── parameters ───────────────────────────────────────────────────────────────

void QuantStudioScreen::inspect_current() {
    auto* ed = current_editor();
    if (!ed || current_is_indicator())
        return;
    const QString path = current_path();
    QJsonObject req{{"cmd", "inspect"}, {"code", ed->toPlainText()}, {"filename", path}};
    client_->request(
        req,
        [this, path](bool ok, const QJsonObject& res, const QString& err) {
            if (current_path() != path)
                return; // the user moved on
            if (!ok) {
                params_title_->setText(tr("PARAMETERS — code does not load"));
                log(err, true);
                return;
            }
            strategy_name_ = res.value("strategy").toString();
            params_title_->setText(tr("PARAMETERS — %1").arg(strategy_name_));
            params_file_ = path;
            fill_params(res.value("params").toObject());
        },
        {}, 60 * 1000);
}

void QuantStudioScreen::fill_params(const QJsonObject& defaults) {
    const QJsonObject saved = param_values_by_file_.value(params_file_);
    const QJsonObject ranges = param_ranges_by_file_.value(params_file_);
    params_->setRowCount(0);
    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        const int r = params_->rowCount();
        params_->insertRow(r);
        auto* name = new QTableWidgetItem(it.key());
        name->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        const QJsonValue val = saved.contains(it.key()) ? saved.value(it.key()) : it.value();
        const QString text =
            QString::fromUtf8(QJsonDocument(QJsonArray{val}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        auto* value = new QTableWidgetItem(text);
        value->setData(Qt::UserRole, QString::fromUtf8(QJsonDocument(QJsonArray{it.value()})
                                                           .toJson(QJsonDocument::Compact))
                                         .mid(1)
                                         .chopped(1)); // the code default
        auto* range = new QTableWidgetItem(ranges.value(it.key()).toString());
        params_->setItem(r, 0, name);
        params_->setItem(r, 1, value);
        params_->setItem(r, 2, range);
    }
}

void QuantStudioScreen::stash_params() {
    if (params_file_.isEmpty())
        return;
    QJsonObject values, ranges;
    for (int r = 0; r < params_->rowCount(); ++r) {
        const QString name = params_->item(r, 0)->text();
        const QString text = params_->item(r, 1)->text();
        if (text != params_->item(r, 1)->data(Qt::UserRole).toString()) {
            const QJsonDocument d = QJsonDocument::fromJson(QStringLiteral("[%1]").arg(text).toUtf8());
            values.insert(name, d.isArray() && !d.array().isEmpty() ? d.array().at(0) : QJsonValue(text));
        }
        const QString rng = params_->item(r, 2)->text().trimmed();
        if (!rng.isEmpty())
            ranges.insert(name, rng);
    }
    param_values_by_file_.insert(params_file_, values);
    param_ranges_by_file_.insert(params_file_, ranges);
}

QJsonObject QuantStudioScreen::param_values() const {
    QJsonObject out;
    if (params_file_ != current_path())
        return out; // table still belongs to another file: run on the code's defaults
    for (int r = 0; r < params_->rowCount(); ++r) {
        const QString text = params_->item(r, 1)->text().trimmed();
        const QJsonDocument d = QJsonDocument::fromJson(QStringLiteral("[%1]").arg(text).toUtf8());
        out.insert(params_->item(r, 0)->text(),
                   d.isArray() && !d.array().isEmpty() ? d.array().at(0) : QJsonValue(text));
    }
    return out;
}

QJsonObject QuantStudioScreen::param_grid() const {
    QJsonObject grid;
    if (params_file_ != current_path())
        return grid;
    for (int r = 0; r < params_->rowCount(); ++r) {
        const QString name = params_->item(r, 0)->text();
        const QString text = params_->item(r, 2)->text().trimmed();
        if (text.isEmpty())
            continue;
        const QStringList colon = text.split(QLatin1Char(':'));
        if (colon.size() == 3) {
            bool a = false, b = false, c = false;
            const double start = colon[0].trimmed().toDouble(&a);
            const double stop = colon[1].trimmed().toDouble(&b);
            const double step = colon[2].trimmed().toDouble(&c);
            if (a && b && c && step > 0) {
                grid.insert(name, QJsonObject{{"start", start}, {"stop", stop}, {"step", step}});
                continue;
            }
        }
        QJsonArray list;
        for (const QString& part : text.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QJsonDocument d = QJsonDocument::fromJson(QStringLiteral("[%1]").arg(part.trimmed()).toUtf8());
            list.append(d.isArray() && !d.array().isEmpty() ? d.array().at(0) : QJsonValue(part.trimmed()));
        }
        if (!list.isEmpty())
            grid.insert(name, list);
    }
    return grid;
}

// ── state ────────────────────────────────────────────────────────────────────

QVariantMap QuantStudioScreen::save_state() const {
    QStringList open;
    for (int i = 0; i < editors_->count(); ++i)
        open << editors_->widget(i)->property("qsPath").toString();
    return {
        {"source", source_->currentData().toString()},
        {"symbol", symbol_->text()},
        {"timeframe", timeframe_->currentText()},
        {"start", start_->text()},
        {"end", end_->text()},
        {"capital", capital_->value()},
        {"commission_bps", commission_bps_->value()},
        {"slippage_bps", slippage_bps_->value()},
        {"allow_short", allow_short_->isChecked()},
        {"exec_account", exec_account_->currentData().toString()},
        {"exec_symbol", exec_symbol_->text()},
        {"exec_exchange", exec_exchange_->currentText()},
        {"exec_product", exec_product_->currentData().toInt()},
        {"exec_max_pos", exec_max_pos_->value()},
        {"exec_max_orders", exec_max_orders_->value()},
        {"exec_fractional", exec_fractional_->isChecked()},
        {"current", current_path()},
        {"open", open},
    };
}

void QuantStudioScreen::restore_state(const QVariantMap& s) {
    if (s.isEmpty())
        return;
    const int src = source_->findData(s.value("source").toString());
    if (src >= 0)
        source_->setCurrentIndex(src);
    if (s.contains("symbol"))
        symbol_->setText(s.value("symbol").toString());
    if (timeframe_->findText(s.value("timeframe").toString()) >= 0)
        timeframe_->setCurrentText(s.value("timeframe").toString());
    start_->setText(s.value("start").toString());
    end_->setText(s.value("end").toString());
    if (s.contains("capital"))
        capital_->setValue(s.value("capital").toDouble());
    if (s.contains("commission_bps"))
        commission_bps_->setValue(s.value("commission_bps").toDouble());
    if (s.contains("slippage_bps"))
        slippage_bps_->setValue(s.value("slippage_bps").toDouble());
    if (s.contains("allow_short"))
        allow_short_->setChecked(s.value("allow_short").toBool());
    // the account choice is restored, never a run: Go live is always a fresh decision
    reload_exec_accounts();
    if (const int a = exec_account_->findData(s.value("exec_account").toString()); a >= 0)
        exec_account_->setCurrentIndex(a);
    exec_symbol_->setText(s.value("exec_symbol").toString());
    if (s.contains("exec_exchange"))
        exec_exchange_->setCurrentText(s.value("exec_exchange").toString());
    if (const int pr = exec_product_->findData(s.value("exec_product", 0).toInt()); pr >= 0)
        exec_product_->setCurrentIndex(pr);
    if (s.contains("exec_max_pos"))
        exec_max_pos_->setValue(s.value("exec_max_pos").toDouble());
    if (s.contains("exec_max_orders"))
        exec_max_orders_->setValue(s.value("exec_max_orders").toInt());
    exec_fractional_->setChecked(s.value("exec_fractional").toBool());
    for (const QString& p : s.value("open").toStringList())
        if (QFileInfo::exists(p))
            open_file(p);
    const QString cur = s.value("current").toString();
    if (QFileInfo::exists(cur))
        open_file(cur);
}

} // namespace fincept::screens
