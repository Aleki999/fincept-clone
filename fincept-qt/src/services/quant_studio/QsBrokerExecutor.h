#pragma once
// QsBrokerExecutor — takes a Quant Studio live strategy to a real broker account.
//
// The strategy runs in scripts/quant_studio (execution "broker") against a shadow
// account and announces the position it wants ({"type":"target","qty":…}). This
// class sends whatever market orders take the account's position *for this run*
// from what has been confirmed filled to that target, one order at a time:
//
//   target  ──clamp(±max position, whole units)──▶  plan_next_order()  ──▶  order
//      ▲                                                                      │
//      └──── executed qty (only from fills read back from the broker) ◀───────┘
//
// Every order goes through UnifiedTrading::place_order(account, order), so the
// terminal's validation, risk gate, rate limits, idempotency and audit trail all
// apply, and an account in Semi-Auto queues each order in the Action Center
// (source "script:quant_studio/<strategy>"). A reversal is sent as a close, then
// an open, never as one order that crosses zero.
//
// Fail-safe: the executor HALTS — sends nothing more for the strategy — on a
// rejected order, a fill it cannot confirm, the per-run order limit, or anything
// else it cannot account for. Flatten still works while halted: it closes exactly
// the quantity this run opened (source "kill_switch", so it is never held for
// approval). A position that was already in the account when the run started is
// reported but never touched.
//
// Stops and targets are evaluated by the strategy on every tick and executed as
// market orders; nothing rests at the broker. If the terminal or the feed stops,
// so does protection: the run's position stays open until flattened.

#include "trading/TradingTypes.h"

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>

#include <algorithm>
#include <cmath>

namespace fincept::services {

/// PURE: the signed quantity of the next order, or 0 for none.
/// `target`/`executed`: signed position of this run (wanted / confirmed filled).
/// A sign change is split: first flatten to 0, then open the other side.
/// `min_unit`: smallest tradable step (1 for whole units, e.g. 1e-6 fractional).
inline double qs_plan_next_order(double target, double executed, double min_unit) {
    const double eps = min_unit * 0.5;
    if (std::abs(target - executed) < eps)
        return 0.0;
    const bool crosses = std::abs(executed) >= eps && std::abs(target) >= eps && ((target > 0) != (executed > 0));
    const double step_to = crosses ? 0.0 : target;
    return step_to - executed;
}

/// PURE: the strategy's wanted position made tradable — rounded toward zero to
/// `min_unit` and clamped to ±max_position (max_position <= 0 means flat only).
inline double qs_clamp_target(double wanted, double max_position, double min_unit) {
    if (!std::isfinite(wanted) || max_position <= 0)
        return 0.0;
    double q = std::clamp(wanted, -max_position, max_position);
    q = std::trunc(q / min_unit) * min_unit;
    return std::abs(q) < min_unit * 0.5 ? 0.0 : q;
}

struct QsExecConfig {
    QString account_id;
    QString symbol;   // broker symbol
    QString exchange; // broker exchange ("" lets the broker default)
    trading::ProductType product = trading::ProductType::Intraday;
    double max_position = 0; // absolute quantity cap for this run (required, > 0)
    int max_orders = 50;     // halt after this many orders in one run
    bool fractional = false; // false: whole units only
    QString strategy;        // class name, for the order source / audit trail
    QString instrument_name; // shown in the confirmation (e.g. from an IBKR contract lookup)
};

/// PURE: the plain ticker inside a broker symbol ("TSX:RY:1234" -> "RY", "AAPL" -> "AAPL").
inline QString qs_bare_symbol(const QString& broker_symbol) {
    const QStringList parts = broker_symbol.split(QLatin1Char(':'));
    return (parts.size() >= 2 ? parts.at(1) : parts.at(0)).trimmed().toUpper();
}

/// PURE: an IBKR order needs the contract id: "EXCHANGE:SYMBOL:CONID".
inline bool qs_ibkr_needs_conid(const QString& broker_id, const QString& broker_symbol) {
    if (broker_id != QLatin1String("ibkr"))
        return false;
    const QStringList parts = broker_symbol.split(QLatin1Char(':'));
    bool numeric = false;
    if (parts.size() >= 3)
        parts.at(2).toLongLong(&numeric);
    return !numeric;
}

class QsBrokerExecutor : public QObject {
    Q_OBJECT
  public:
    /// One account the user can pick.
    struct AccountChoice {
        QString id;
        QString label;        // "Alpaca - main (LIVE)"
        QString broker_id;
        bool live = false;    // trading_mode == "live"
        QStringList exchanges;
        QString default_exchange;
    };
    /// Active broker accounts plus the built-in paper account. GUI thread.
    static QVector<AccountChoice> accounts();
    /// The Client Portal Gateway address stored on an IBKR account; with no id, the first
    /// active IBKR account's; "https://localhost:5000" when none is set.
    static QString ibkr_gateway(const QString& account_id = {});

    explicit QsBrokerExecutor(QObject* parent = nullptr);
    ~QsBrokerExecutor() override;

    /// Arm for one run. False (and `error`) when the config cannot be traded.
    /// Reads the account's current position in the symbol in the background
    /// and reports it (it is never traded). GUI thread.
    bool start(const QsExecConfig& cfg, QString* error);
    /// The strategy's new wanted position. GUI thread.
    void on_target(double qty, double ref_price, const QString& reason);
    /// Last traded price seen by the strategy (local paper fills need one).
    void set_reference_price(double price) { if (price > 0 && std::isfinite(price)) ref_price_ = price; }
    /// Stop sending strategy orders. A queued approval is rejected. Idempotent.
    void halt(const QString& why);
    /// Close this run's confirmed position (and stop the strategy's orders).
    void flatten();
    /// End of run: halt. The run's position is still tracked, so Flatten keeps working.
    void stop();
    /// Stop tracking the last run (its position, if any, stays in the account). Refused while busy().
    void forget();
    /// An order is in flight or waiting for approval.
    bool busy() const { return inflight_; }

    bool armed() const { return armed_; }
    bool halted() const { return halted_; }
    double executed() const { return executed_; }
    double target() const { return target_; }
    const QsExecConfig& config() const { return cfg_; }
    bool is_live_account() const { return live_; }

  signals:
    void log(const QString& msg, bool error);
    /// One row for the broker-orders table: time, side, qty, status, price, order_id, note.
    void order_event(const QJsonObject& ev);
    void position_changed(double executed, double target);
    void halted_changed(bool halted, const QString& why);

  private:
    void pump();
    void send(double signed_qty, bool flatten_order);
    void on_placed(quint64 gen, const QString& client_ref, double signed_qty, bool flatten_order,
                   const trading::UnifiedOrderResponse& r);
    void on_fill(quint64 gen, const QString& order_id, double signed_ordered, double filled_abs, double avg,
                 int outcome, const QString& detail);
    void on_approval(const QString& pending_id, const QString& broker_order_id);
    void on_approval_rejected(const QString& pending_id, const QString& reason);
    void emit_order(const QString& side, double qty, const QString& status, double price, const QString& id,
                    const QString& note);
    double min_unit() const { return cfg_.fractional ? 1e-6 : 1.0; }
    QString source() const;

    QsExecConfig cfg_;
    bool armed_ = false;
    bool halted_ = false;
    bool live_ = false;
    bool local_paper_ = false; // fills synchronously at the reference price
    bool flattening_ = false;
    bool inflight_ = false;
    double executed_ = 0;
    double target_ = 0;
    double ref_price_ = 0;
    int orders_sent_ = 0;
    QString pending_approval_;
    double pending_qty_ = 0;
    bool pending_is_flatten_ = false;
    QString current_key_;    // table row of the order in progress
    quint64 generation_ = 0; // bumps every start(): late callbacks of an old run are dropped
};

} // namespace fincept::services
