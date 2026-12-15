#pragma once
// QuantStudioClient — the terminal's side of scripts/quant_studio_cli.py.
//
// One request is one JSON object written to the script's stdin; the reply is
// one JSON object on stdout ({"ok": true, ...} or {"ok": false, "error": ...}).
// Long jobs (optimise, walk-forward) report "PROGRESS <done>/<total>" on stderr.
// A live session instead streams one JSON event per stdout line until stopped.
//
// Strategy code is the user's own and runs in that child process, so the only
// stored credential handed to it is LSE_API_KEY (the LSE Data source); every
// other key in SecureStorage stays out of its environment.

#include <QJsonObject>
#include <QObject>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>

namespace fincept::services {

class QuantStudioClient : public QObject {
    Q_OBJECT
  public:
    using Reply = std::function<void(bool ok, const QJsonObject& result, const QString& error)>;
    using Progress = std::function<void(int done, int total)>;
    using Event = std::function<void(const QJsonObject& event)>;
    using Finished = std::function<void(const QString& reason)>;

    explicit QuantStudioClient(QObject* parent = nullptr);
    ~QuantStudioClient() override;

    /// Run one command. Returns a token that cancel() accepts; the reply is
    /// delivered on the GUI thread (a cancelled run replies ok=false, "Cancelled").
    std::shared_ptr<std::atomic<bool>> request(const QJsonObject& req, Reply on_reply, Progress on_progress = {},
                                               int timeout_ms = 15 * 60 * 1000);

    /// Start a live paper session (cmd "live"). Only one at a time: a second
    /// start stops the first. `on_event` gets every JSON event line.
    void start_live(const QJsonObject& req, Event on_event, Finished on_finished);
    void stop_live();
    bool live_running() const { return live_cancel_ != nullptr; }

    /// The script relative to the terminal's scripts dir.
    static QString script() { return QStringLiteral("quant_studio_cli.py"); }

  private:
    std::shared_ptr<std::atomic<bool>> live_cancel_;
    quint64 live_generation_ = 0;
};

} // namespace fincept::services
