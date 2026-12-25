#pragma once
// QUANT STUDIO — write strategies and indicators in Python, backtest them,
// stress-test them (parameter sweep, walk-forward, Monte Carlo) and run them
// live (local simulation, or orders to a connected broker account), in one screen.
//
//   left    workspace: strategies/, indicators/, the local data library
//   centre  editor tabs (Ctrl+Enter runs, Ctrl+S saves) over the result tabs
//   right   parameters of the open strategy: value + optional sweep range
//
// All computation is scripts/quant_studio (see QuantStudioClient). Files live
// in the workspace folder the engine reports (FINCEPT_DATA_DIR/quant_studio).

#include "screens/common/IStatefulScreen.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QWidget>

#include <atomic>
#include <memory>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QSplitter;
class QTabWidget;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace fincept::services {
class QuantStudioClient;
class QsBrokerExecutor;
struct QsExecConfig;
}

namespace fincept::screens {

namespace quant_studio {
class QsChart;
class QsCodeEditor;
class QsHistogram;
} // namespace quant_studio

class QuantStudioScreen : public QWidget, public IStatefulScreen {
    Q_OBJECT
  public:
    explicit QuantStudioScreen(QWidget* parent = nullptr);
    ~QuantStudioScreen() override;

    void restore_state(const QVariantMap& state) override;
    QVariantMap save_state() const override;
    QString state_key() const override { return QStringLiteral("quant_studio"); }

  protected:
    void showEvent(QShowEvent* e) override;
    void changeEvent(QEvent* e) override;

  private:
    enum class Job { None, Backtest, Optimize, WalkForward, MonteCarlo, Indicator, Import, Inspect, Forward, ForwardStart };

    // ── build (QuantStudioScreen.cpp) ────────────────────────────────────────
    void build_ui();
    QWidget* build_toolbar();
    QWidget* build_workspace_panel();
    QWidget* build_params_panel();
    QWidget* build_results();
    void apply_styles();

    // ── workspace & editor (QuantStudioScreen.cpp) ───────────────────────────
    void load_workspace();
    void populate_workspace(const QJsonObject& ws);
    void open_file(const QString& path);
    void new_file(bool indicator);
    bool save_current();
    void save_all();
    void on_tab_changed(int index);
    bool close_tab(int index);
    quant_studio::QsCodeEditor* current_editor() const;
    QString current_path() const;
    bool current_is_indicator() const;
    void mark_dirty(quant_studio::QsCodeEditor* ed, bool dirty);

    // ── params ───────────────────────────────────────────────────────────────
    void inspect_current();
    void fill_params(const QJsonObject& defaults);
    void stash_params();
    QJsonObject param_values() const;
    QJsonObject param_grid() const;

    // ── runs (QuantStudioScreen_Run.cpp) ─────────────────────────────────────
    QJsonObject base_request(const QString& cmd) const;
    void run_primary(); // backtest, or indicator preview for an indicator file
    void run_backtest();
    void run_optimize();
    void run_walkforward();
    void run_montecarlo();
    // forward test (paper trading on bars that close after the start)
    void run_forward();
    void start_forward(bool replace);
    void delete_forward();
    void render_forward(const QJsonObject& res);
    void run_indicator_preview();
    void import_data();
    void toggle_live();
    void cancel_job();
    void start_job(Job job, const QJsonObject& req, const QString& label);
    void finish_job();
    void on_reply(Job job, bool ok, const QJsonObject& res, const QString& error);
    void on_live_event(const QJsonObject& ev);
    void on_live_finished(const QString& reason);
    // broker execution (QuantStudioScreen_Run.cpp)
    void reload_exec_accounts();
    void on_exec_account_changed();
    bool confirm_broker_run(const services::QsExecConfig& cfg, const QString& account_label, bool live);
    void begin_broker_live(QJsonObject req, const services::QsExecConfig& cfg, bool live);
    void launch_live(const QJsonObject& req, bool to_broker);
    void stop_live_with_prompt();
    void on_exec_order(const QJsonObject& ev);
    void update_exec_status();
    void set_busy(bool busy, const QString& label = {});
    void log(const QString& line, bool error = false);
    void show_error(const QString& error);

    // ── result rendering (QuantStudioScreen_Run.cpp) ─────────────────────────
    void render_backtest(const QJsonObject& res);
    void render_series(const QJsonObject& series, const QJsonArray& trades, bool with_equity);
    void render_optimize(const QJsonObject& res);
    void render_walkforward(const QJsonObject& res);
    void render_montecarlo(const QJsonObject& res);
    void render_indicator(const QJsonObject& res);
    void render_indicator_registry(const QJsonArray& list, const QJsonArray& errors);
    void reset_live_view();
    void refresh_live_chart();

    services::QuantStudioClient* client_ = nullptr;
    services::QsBrokerExecutor* exec_ = nullptr;
    QString strategy_name_; // class name the last inspect reported
    bool broker_run_ = false; // the live run (current or last) sent orders through exec_
    bool stopping_ = false;   // Stop pressed: late strategy events trade nothing
    std::shared_ptr<std::atomic<bool>> job_token_;
    Job job_ = Job::None;
    bool workspace_loaded_ = false;
    bool workspace_loading_ = false;
    QString pending_open_;

    QString root_dir_, strategies_dir_, indicators_dir_, data_dir_;
    QStringList objectives_;

    // toolbar
    QComboBox* source_ = nullptr;
    QLineEdit* symbol_ = nullptr;
    QComboBox* timeframe_ = nullptr;
    QLineEdit* start_ = nullptr;
    QLineEdit* end_ = nullptr;
    QDoubleSpinBox* capital_ = nullptr;
    QDoubleSpinBox* commission_bps_ = nullptr;
    QDoubleSpinBox* slippage_bps_ = nullptr;
    QCheckBox* allow_short_ = nullptr;
    QPushButton* run_btn_ = nullptr;
    QPushButton* opt_btn_ = nullptr;
    QPushButton* wf_btn_ = nullptr;
    QPushButton* mc_btn_ = nullptr;
    QPushButton* fwd_btn_ = nullptr;
    QString forward_id_; // the forward test last shown
    QPushButton* live_btn_ = nullptr;
    QPushButton* cancel_btn_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;

    // workspace
    QTreeWidget* files_ = nullptr;
    QTabWidget* editors_ = nullptr;

    // params panel
    QLabel* params_title_ = nullptr;
    QTableWidget* params_ = nullptr;
    QComboBox* objective_ = nullptr;
    QSpinBox* folds_ = nullptr;
    QCheckBox* anchored_ = nullptr;
    QSpinBox* mc_runs_ = nullptr;
    QComboBox* mc_method_ = nullptr;
    // execution (right panel)
    QComboBox* exec_account_ = nullptr; // data "" = local simulation
    QLineEdit* exec_symbol_ = nullptr;  // empty = the data symbol
    QComboBox* exec_exchange_ = nullptr;
    QComboBox* exec_product_ = nullptr;
    QDoubleSpinBox* exec_max_pos_ = nullptr;
    QSpinBox* exec_max_orders_ = nullptr;
    QCheckBox* exec_fractional_ = nullptr;
    QHash<QString, QJsonObject> param_values_by_file_; // path -> {name: value}
    QHash<QString, QJsonObject> param_ranges_by_file_; // path -> {name: "range text"}
    QString params_file_;                               // file the table shows

    // results
    QTabWidget* results_ = nullptr;
    QTableWidget* stats_ = nullptr;
    QLabel* headline_ = nullptr;
    quant_studio::QsChart* price_chart_ = nullptr;
    quant_studio::QsChart* equity_chart_ = nullptr;
    QTableWidget* trades_ = nullptr;
    QTableWidget* opt_table_ = nullptr;
    QLabel* opt_summary_ = nullptr;
    QTableWidget* wf_table_ = nullptr;
    QLabel* wf_summary_ = nullptr;
    quant_studio::QsChart* wf_chart_ = nullptr;
    quant_studio::QsHistogram* mc_hist_ = nullptr;
    QTableWidget* mc_table_ = nullptr;
    QTableWidget* ind_table_ = nullptr;
    QPlainTextEdit* console_ = nullptr;

    // live
    QLabel* live_quote_ = nullptr;
    QLabel* live_account_ = nullptr;
    quant_studio::QsChart* live_chart_ = nullptr;
    QTableWidget* live_fills_ = nullptr;
    QTableWidget* live_orders_ = nullptr;
    QLabel* exec_status_ = nullptr;
    QPushButton* flatten_btn_ = nullptr;
    QVector<qint64> live_t_;
    QVector<double> live_o_, live_h_, live_l_, live_c_;
    QHash<QString, QVector<double>> live_ind_;
    QStringList live_overlays_;
    QVector<double> live_equity_;
    QJsonArray last_trades_;

    QSplitter* main_split_ = nullptr;
    QSplitter* centre_split_ = nullptr;
};

} // namespace fincept::screens
