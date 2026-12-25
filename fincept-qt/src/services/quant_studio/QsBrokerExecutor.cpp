#include "services/quant_studio/QsBrokerExecutor.h"

#include "core/logging/Logger.h"
#include "trading/AccountManager.h"
#include "trading/ActionCenter.h"
#include "trading/BrokerInterface.h"
#include "trading/BrokerRegistry.h"
#include "trading/OrderThreadPool.h"
#include "trading/UnifiedTrading.h"

#include <QDateTime>
#include <QMetaObject>
#include <QPointer>
#include <QThread>
#include <QtConcurrent>

namespace fincept::services {

namespace {

constexpr const char* kTag = "QuantStudioExec";

// Fill confirmation: a successful place_order means ACCEPTED, not filled. The position
// of this run only ever moves by what the broker's order book reports as filled.
constexpr int kFillPollFirstDelayMs = 800;
constexpr int kFillPollIntervalMs = 1500;
constexpr int kFillPollAttempts = 20; // ≈ 30 s

enum Outcome { kFilled = 0, kDead = 1, kUnconfirmed = 2 };

struct FillResult {
    int outcome = kUnconfirmed;
    double filled = 0;
    double avg = 0;
    QString detail = QStringLiteral("no status reported by the broker yet");
};

bool status_filled(const QString& s) {
    return s == "filled" || s == "complete" || s == "completed" || s == "executed" || s == "traded";
}

bool status_dead(const QString& s) {
    return s == "rejected" || s == "cancelled" || s == "canceled" || s == "expired" || s == "lapsed" ||
           s == "cancelled_amo" || s == "failed";
}

// BLOCKING: broker round-trips and sleeps. blocking_thread_pool() only.
FillResult await_fill(const QString& account_id, const QString& order_id) {
    FillResult fr;
    auto* broker = trading::AccountManager::instance().broker_for(account_id);
    if (!broker) {
        fr.detail = QStringLiteral("broker not available to confirm the fill");
        return fr;
    }
    const auto creds = trading::AccountManager::instance().load_credentials(account_id);
    for (int attempt = 0; attempt < kFillPollAttempts; ++attempt) {
        QThread::msleep(attempt == 0 ? kFillPollFirstDelayMs : kFillPollIntervalMs);
        const auto book = broker->get_orders(creds);
        if (!book.success || !book.data.has_value()) {
            fr.detail = QStringLiteral("order book unreadable (%1)").arg(book.error);
            continue;
        }
        const trading::BrokerOrderInfo* info = nullptr;
        for (const auto& o : *book.data)
            if (o.order_id == order_id || (!o.exchange_order_id.isEmpty() && o.exchange_order_id == order_id)) {
                info = &o;
                break;
            }
        if (!info) {
            fr.detail = QStringLiteral("order not found in the broker order book");
            continue;
        }
        const QString st = info->status.trimmed().toLower();
        fr.filled = info->filled_qty;
        fr.avg = info->avg_price;
        if (status_filled(st)) {
            if (fr.filled <= 0)
                fr.filled = info->quantity; // brokers that report the status but not filled_qty
            fr.outcome = kFilled;
            fr.detail = info->status;
            return fr;
        }
        if (status_dead(st)) {
            fr.outcome = kDead;
            fr.detail = info->message.isEmpty() ? info->status : info->status + QStringLiteral(": ") + info->message;
            return fr;
        }
        fr.detail = QStringLiteral("still '%1' at the broker").arg(info->status);
    }
    return fr;
}

QString fmt_qty(double q) {
    return QString::number(q, 'g', 10);
}

} // namespace

// ── accounts ────────────────────────────────────────────────────────────────

QVector<QsBrokerExecutor::AccountChoice> QsBrokerExecutor::accounts() {
    QVector<AccountChoice> out;
    auto& am = trading::AccountManager::instance();
    const auto builtin = am.builtin_paper_account();
    if (!builtin.paper_portfolio_id.isEmpty()) {
        AccountChoice c;
        c.id = builtin.account_id;
        c.label = QObject::tr("Built-in paper account (PAPER)");
        c.broker_id = builtin.broker_id;
        out.push_back(c);
    }
    for (const auto& a : am.active_accounts()) {
        AccountChoice c;
        c.id = a.account_id;
        c.broker_id = a.broker_id;
        c.live = a.trading_mode == QLatin1String("live");
        const QString name = a.display_name.isEmpty() ? a.broker_id : a.display_name;
        c.label = QStringLiteral("%1 (%2)").arg(name, c.live ? QStringLiteral("LIVE") : QStringLiteral("PAPER"));
        if (auto* b = trading::BrokerRegistry::instance().get(a.broker_id)) {
            c.exchanges = b->profile().exchanges;
            c.default_exchange = b->profile().default_exchange;
        }
        out.push_back(c);
    }
    return out;
}

QString QsBrokerExecutor::ibkr_gateway(const QString& account_id) {
    auto& am = trading::AccountManager::instance();
    QString id = account_id;
    if (id.isEmpty())
        for (const auto& a : am.active_accounts())
            if (a.broker_id == QLatin1String("ibkr")) {
                id = a.account_id;
                break;
            }
    if (!id.isEmpty() && am.get_account(id).broker_id == QLatin1String("ibkr")) {
        // IBKRBroker keeps the gateway URL as the session's access token, the entered one as api_secret
        const auto creds = am.load_credentials(id);
        for (const QString& v : {creds.access_token, creds.api_secret})
            if (v.startsWith(QLatin1String("http")))
                return v.trimmed();
    }
    return QStringLiteral("https://localhost:5000");
}

// ── lifecycle ───────────────────────────────────────────────────────────────

QsBrokerExecutor::QsBrokerExecutor(QObject* parent) : QObject(parent) {
    auto& ac = trading::ActionCenter::instance();
    connect(&ac, &trading::ActionCenter::order_approved, this, &QsBrokerExecutor::on_approval);
    connect(&ac, &trading::ActionCenter::order_rejected, this, &QsBrokerExecutor::on_approval_rejected);
}

QsBrokerExecutor::~QsBrokerExecutor() {
    if (!pending_approval_.isEmpty())
        trading::ActionCenter::instance().reject_order(pending_approval_,
                                                       QStringLiteral("Quant Studio closed before approval"));
}

QString QsBrokerExecutor::source() const {
    QString s = cfg_.strategy.isEmpty() ? QStringLiteral("strategy") : cfg_.strategy;
    return QStringLiteral("script:quant_studio/") + s;
}

bool QsBrokerExecutor::start(const QsExecConfig& cfg, QString* error) {
    auto fail = [error](const QString& e) {
        if (error)
            *error = e;
        return false;
    };
    if (armed_ && !halted_)
        return fail(tr("A broker run is already active."));
    if (inflight_)
        return fail(tr("The previous run's last order is still being confirmed."));
    if (armed_ && executed_ != 0)
        return fail(tr("The previous run still holds a position: flatten it or leave it first."));
    if (cfg.account_id.isEmpty())
        return fail(tr("Pick an account."));
    if (cfg.symbol.trimmed().isEmpty())
        return fail(tr("Enter the broker symbol."));
    if (!(cfg.max_position > 0))
        return fail(tr("Set a max position above zero: it caps what the strategy can hold at the broker."));
    if (cfg.max_orders < 1)
        return fail(tr("Set max orders per run to at least 1."));
    if (qs_ibkr_needs_conid(trading::AccountManager::instance().get_account(cfg.account_id).broker_id, cfg.symbol))
        return fail(tr("IBKR orders need the contract id: broker symbol EXCHANGE:SYMBOL:CONID (Go live looks it "
                       "up for you)."));
    if (cfg.product == trading::ProductType::CoverOrder || cfg.product == trading::ProductType::BracketOrder)
        return fail(tr("Cover and bracket products are not supported: use Intraday, Delivery, Margin or MTF."));

    auto& am = trading::AccountManager::instance();
    const auto acct = am.get_account(cfg.account_id);
    if (acct.account_id.isEmpty())
        return fail(tr("Account not found."));
    if (!trading::is_builtin_paper_account(acct.account_id) && !acct.is_active)
        return fail(tr("That account is deactivated."));
    if (am.connection_state(cfg.account_id) == trading::ConnectionState::TokenExpired)
        return fail(tr("The broker session for that account has expired: reconnect it in Accounts first."));

    cfg_ = cfg;
    cfg_.symbol = cfg.symbol.trimmed().toUpper();
    cfg_.exchange = cfg.exchange.trimmed().toUpper();
    live_ = acct.trading_mode == QLatin1String("live");
    // Paper accounts on the local simulator fill a market order on the spot at the
    // reference price we pass; everything else (live, broker-hosted paper) is polled.
    local_paper_ = !live_ && !trading::UnifiedTrading::instance().uses_native_paper(cfg_.account_id);
    ++generation_;
    armed_ = true;
    halted_ = false;
    flattening_ = false;
    inflight_ = false;
    executed_ = target_ = 0;
    orders_sent_ = 0;
    pending_approval_.clear();
    emit halted_changed(false, {});
    emit position_changed(0, 0);

    const QString venue = local_paper_ ? tr("local paper simulator") : (live_ ? tr("LIVE broker") : tr("broker paper"));
    emit log(tr("Broker execution armed: %1 %2 on %3 (%4), max position %5, max %6 orders, source %7")
                 .arg(cfg_.symbol, cfg_.exchange.isEmpty() ? QStringLiteral("-") : cfg_.exchange,
                      acct.display_name.isEmpty() ? acct.broker_id : acct.display_name, venue,
                      fmt_qty(cfg_.max_position))
                 .arg(cfg_.max_orders)
                 .arg(source()),
             false);
    if (trading::ActionCenter::instance().should_queue(cfg_.account_id, QStringLiteral("placeorder")))
        emit log(tr("This account is in Semi-Auto: every order waits for approval in the Action Center."), false);
    LOG_INFO(kTag, QStringLiteral("armed %1 %2 live=%3").arg(cfg_.symbol, source()).arg(live_));

    // Report (never trade) a position the account already holds in the symbol.
    if (!local_paper_) {
        QPointer<QsBrokerExecutor> self = this;
        const QString account_id = cfg_.account_id, symbol = cfg_.symbol;
        const quint64 gen = generation_;
        (void)QtConcurrent::run(&trading::blocking_thread_pool(), [self, account_id, symbol, gen]() {
            auto* broker = trading::AccountManager::instance().broker_for(account_id);
            if (!broker)
                return;
            const auto resp = broker->get_positions(trading::AccountManager::instance().load_credentials(account_id));
            double existing = 0;
            QString err;
            if (resp.success && resp.data.has_value()) {
                // brokers report the plain ticker, or the same EXCHANGE:SYMBOL[:id] form we send
                for (const auto& p : *resp.data)
                    if (p.symbol.compare(symbol, Qt::CaseInsensitive) == 0 ||
                        qs_bare_symbol(p.symbol) == qs_bare_symbol(symbol))
                        existing += p.quantity;
            } else {
                err = resp.error;
            }
            QMetaObject::invokeMethod(
                self.data(),
                [self, gen, existing, err]() {
                    if (!self || gen != self->generation_)
                        return;
                    if (!err.isEmpty())
                        emit self->log(tr("Could not read the account's positions (%1).").arg(err), true);
                    else if (existing != 0)
                        emit self->log(tr("The account already holds %1 %2. Quant Studio leaves it alone: it trades "
                                          "and flattens only its own quantity on top.")
                                           .arg(fmt_qty(existing), qs_bare_symbol(self->cfg_.symbol)),
                                       false);
                },
                Qt::QueuedConnection);
        });
    }
    return true;
}

void QsBrokerExecutor::stop() {
    if (!armed_)
        return;
    halt(tr("run stopped"));
    emit log(tr("Broker run ended. This run's position at the broker: %1 %2.").arg(fmt_qty(executed_), cfg_.symbol),
             false);
}

void QsBrokerExecutor::forget() {
    if (!armed_ || inflight_)
        return;
    if (executed_ != 0)
        emit log(tr("No longer tracking the previous run's %1 %2: it stays in the account.")
                     .arg(fmt_qty(executed_), cfg_.symbol),
                 false);
    ++generation_;
    armed_ = halted_ = flattening_ = false;
    executed_ = target_ = 0;
    emit position_changed(0, 0);
}

void QsBrokerExecutor::halt(const QString& why) {
    if (!armed_)
        return;
    if (!pending_approval_.isEmpty() && !flattening_) {
        trading::ActionCenter::instance().reject_order(pending_approval_, QStringLiteral("Quant Studio: ") + why);
        // on_approval_rejected clears it and the in-flight flag
    }
    if (halted_)
        return;
    halted_ = true;
    emit halted_changed(true, why);
    emit log(tr("Broker execution halted: %1. No more strategy orders will be sent.").arg(why), true);
    LOG_WARN(kTag, QStringLiteral("halted: %1").arg(why));
}

void QsBrokerExecutor::flatten() {
    if (!armed_)
        return;
    halt(tr("flatten requested"));
    flattening_ = true;
    target_ = 0;
    emit position_changed(executed_, target_);
    if (std::abs(executed_) < min_unit() * 0.5) {
        emit log(tr("Nothing to flatten: this run holds no position."), false);
        return;
    }
    emit log(tr("Flattening %1 %2…").arg(fmt_qty(executed_), cfg_.symbol), false);
    pump();
}

// ── targets → orders ─────────────────────────────────────────────────────────

void QsBrokerExecutor::on_target(double qty, double ref_price, const QString& reason) {
    if (!armed_ || halted_)
        return;
    set_reference_price(ref_price);
    const double clamped = qs_clamp_target(qty, cfg_.max_position, min_unit());
    if (std::abs(clamped - qty) > 1e-9 && std::abs(qty) > cfg_.max_position)
        emit log(tr("Strategy wants %1, capped at the max position %2.").arg(fmt_qty(qty), fmt_qty(clamped)), false);
    target_ = clamped;
    emit position_changed(executed_, target_);
    Q_UNUSED(reason);
    pump();
}

void QsBrokerExecutor::pump() {
    if (!armed_ || inflight_)
        return;
    if (halted_ && !flattening_)
        return;
    const double qty = qs_plan_next_order(target_, executed_, min_unit());
    if (qty == 0.0) {
        if (flattening_) {
            flattening_ = false;
            emit log(tr("Flat: this run holds no position."), false);
        }
        return;
    }
    if (!flattening_ && orders_sent_ >= cfg_.max_orders) {
        halt(tr("reached the limit of %1 orders for this run").arg(cfg_.max_orders));
        return;
    }
    send(qty, flattening_);
}

void QsBrokerExecutor::send(double signed_qty, bool flatten_order) {
    trading::UnifiedOrder order;
    order.symbol = cfg_.symbol;
    order.exchange = cfg_.exchange;
    order.side = signed_qty > 0 ? trading::OrderSide::Buy : trading::OrderSide::Sell;
    order.order_type = trading::OrderType::Market;
    order.quantity = std::abs(signed_qty);
    order.product_type = cfg_.product;
    // The local simulator fills a market order at the price it is handed; brokers ignore it.
    if (local_paper_)
        order.price = ref_price_;
    // A person pressed Flatten: that is the terminal's kill-switch kind (never held for
    // approval, as a protective close must not be). Strategy orders are automated.
    order.source = flatten_order ? QStringLiteral("kill_switch") : source();

    if (local_paper_ && !(ref_price_ > 0)) {
        halt(tr("no reference price yet for a paper fill"));
        return;
    }

    inflight_ = true;
    ++orders_sent_;
    current_key_ = QStringLiteral("%1-%2").arg(generation_).arg(orders_sent_ + (flatten_order ? 100000 : 0));
    const QString side = signed_qty > 0 ? QStringLiteral("buy") : QStringLiteral("sell");
    const QString client_ref = QStringLiteral("qs-%1-%2").arg(generation_).arg(orders_sent_);

    auto& ac = trading::ActionCenter::instance();
    if (!flatten_order && ac.should_queue(cfg_.account_id, QStringLiteral("placeorder"))) {
        const QString pid =
            ac.queue_order(cfg_.account_id, QStringLiteral("placeorder"), trading::ActionCenter::serialize_unified_order(order));
        if (pid.isEmpty()) {
            inflight_ = false;
            emit_order(side, order.quantity, tr("not queued"), 0, {}, tr("approval queue failed"));
            halt(tr("the order could not be queued for approval"));
            return;
        }
        pending_approval_ = pid;
        pending_qty_ = signed_qty;
        pending_is_flatten_ = false;
        emit_order(side, order.quantity, tr("awaiting approval"), ref_price_, pid, tr("Action Center"));
        emit log(tr("Order %1 %2 %3 queued for approval (%4).").arg(side, fmt_qty(order.quantity), cfg_.symbol, pid),
                 false);
        return;
    }

    emit_order(side, order.quantity, tr("sending"), ref_price_, {}, flatten_order ? tr("flatten") : QString());
    QPointer<QsBrokerExecutor> self = this;
    const QString account_id = cfg_.account_id;
    const quint64 gen = generation_;
    (void)QtConcurrent::run(&trading::order_thread_pool(),
                            [self, account_id, order, gen, client_ref, signed_qty, flatten_order]() {
                                const auto r = trading::UnifiedTrading::instance().place_order(account_id, order);
                                if (!self)
                                    return;
                                QMetaObject::invokeMethod(
                                    self.data(),
                                    [self, gen, client_ref, signed_qty, flatten_order, r]() {
                                        if (self)
                                            self->on_placed(gen, client_ref, signed_qty, flatten_order, r);
                                    },
                                    Qt::QueuedConnection);
                            });
}

void QsBrokerExecutor::on_placed(quint64 gen, const QString& client_ref, double signed_qty, bool flatten_order,
                                 const trading::UnifiedOrderResponse& r) {
    Q_UNUSED(client_ref);
    if (gen != generation_)
        return;
    const QString side = signed_qty > 0 ? QStringLiteral("buy") : QStringLiteral("sell");
    if (!r.success) {
        inflight_ = false;
        emit_order(side, std::abs(signed_qty), tr("rejected"), 0, r.order_id, r.message);
        flattening_ = false;
        halt(tr("order rejected: %1").arg(r.message));
        return;
    }
    if (local_paper_) {
        on_fill(gen, r.order_id, signed_qty, std::abs(signed_qty), ref_price_, kFilled, tr("paper fill"));
        return;
    }
    emit_order(side, std::abs(signed_qty), tr("accepted"), 0, r.order_id, tr("confirming fill…"));
    if (r.order_id.trimmed().isEmpty()) {
        on_fill(gen, r.order_id, signed_qty, 0, 0, kUnconfirmed, tr("the broker returned no order id"));
        return;
    }
    QPointer<QsBrokerExecutor> self = this;
    const QString account_id = cfg_.account_id, order_id = r.order_id;
    Q_UNUSED(flatten_order);
    (void)QtConcurrent::run(&trading::blocking_thread_pool(), [self, account_id, order_id, gen, signed_qty]() {
        const FillResult fr = await_fill(account_id, order_id);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, gen, order_id, signed_qty, fr]() {
                if (self)
                    self->on_fill(gen, order_id, signed_qty, fr.filled, fr.avg, fr.outcome, fr.detail);
            },
            Qt::QueuedConnection);
    });
}

void QsBrokerExecutor::on_fill(quint64 gen, const QString& order_id, double signed_ordered, double filled_abs,
                               double avg, int outcome, const QString& detail) {
    if (gen != generation_)
        return;
    inflight_ = false;
    const double sign = signed_ordered > 0 ? 1.0 : -1.0;
    const QString side = sign > 0 ? QStringLiteral("buy") : QStringLiteral("sell");
    const double filled = std::min(std::abs(filled_abs), std::abs(signed_ordered));
    if (filled > 0) {
        executed_ += sign * filled;
        if (std::abs(executed_) < 1e-9)
            executed_ = 0;
        emit position_changed(executed_, target_);
    }
    switch (outcome) {
    case kFilled:
        emit_order(side, filled, tr("filled"), avg, order_id, detail);
        emit log(tr("FILLED %1 %2 %3 @ %4 → run position %5")
                     .arg(side, fmt_qty(filled), cfg_.symbol, QString::number(avg, 'f', 4), fmt_qty(executed_)),
                 false);
        if (filled + 1e-9 < std::abs(signed_ordered)) {
            flattening_ = false;
            halt(tr("order %1 reported filled for %2 of %3").arg(order_id, fmt_qty(filled), fmt_qty(std::abs(signed_ordered))));
            return;
        }
        pump();
        return;
    case kDead:
        emit_order(side, filled, tr("dead"), avg, order_id, detail);
        flattening_ = false;
        halt(filled > 0 ? tr("order %1 partly filled (%2) then %3").arg(order_id, fmt_qty(filled), detail)
                        : tr("order %1 not filled: %2").arg(order_id, detail));
        return;
    default:
        emit_order(side, filled, tr("unconfirmed"), avg, order_id, detail);
        flattening_ = false;
        halt(tr("could not confirm the fill of order %1 (%2): check the position at the broker").arg(order_id, detail));
        return;
    }
}

// ── Semi-Auto approvals ──────────────────────────────────────────────────────

void QsBrokerExecutor::on_approval(const QString& pending_id, const QString& broker_order_id) {
    if (pending_id.isEmpty() || pending_id != pending_approval_)
        return;
    pending_approval_.clear();
    emit log(tr("Order %1 approved.").arg(pending_id), false);
    trading::UnifiedOrderResponse r;
    r.success = true;
    r.order_id = broker_order_id;
    on_placed(generation_, {}, pending_qty_, pending_is_flatten_, r);
}

void QsBrokerExecutor::on_approval_rejected(const QString& pending_id, const QString& reason) {
    if (pending_id.isEmpty() || pending_id != pending_approval_)
        return;
    pending_approval_.clear();
    inflight_ = false;
    const QString side = pending_qty_ > 0 ? QStringLiteral("buy") : QStringLiteral("sell");
    emit_order(side, std::abs(pending_qty_), tr("not approved"), 0, pending_id, reason);
    // The person said no to this order: accept the difference instead of asking again
    // for the same order. The strategy's next change of mind is asked for afresh.
    target_ = executed_;
    emit position_changed(executed_, target_);
    emit log(tr("Order %1 was not approved (%2). The strategy's position and this run's position now differ until "
                "its next signal.")
                 .arg(pending_id, reason),
             true);
    pump(); // a Flatten pressed while this was waiting goes out now
}

void QsBrokerExecutor::emit_order(const QString& side, double qty, const QString& status, double price,
                                  const QString& id, const QString& note) {
    QJsonObject ev;
    ev["key"] = current_key_; // one row per order in the table, updated as it progresses
    ev["time"] = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    ev["side"] = side;
    ev["qty"] = qty;
    ev["status"] = status;
    ev["price"] = price;
    ev["order_id"] = id;
    ev["note"] = note;
    emit order_event(ev);
}

} // namespace fincept::services
