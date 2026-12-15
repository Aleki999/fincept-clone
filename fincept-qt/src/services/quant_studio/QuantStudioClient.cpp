#include "services/quant_studio/QuantStudioClient.h"

#include "python/PythonRunner.h"

#include <QJsonDocument>
#include <QJsonParseError>
#include <QPointer>
#include <QRegularExpression>

namespace fincept::services {

namespace {

python::PythonRunner::RunOptions qs_client_base_options(const QJsonObject& req) {
    python::PythonRunner::RunOptions opts;
    opts.stdin_data = QJsonDocument(req).toJson(QJsonDocument::Compact);
    opts.credential_allowlist = QStringList{QStringLiteral("LSE_API_KEY")};
    opts.max_output_bytes = 256LL * 1024 * 1024;
    return opts;
}

} // namespace

QuantStudioClient::QuantStudioClient(QObject* parent) : QObject(parent) {}

QuantStudioClient::~QuantStudioClient() {
    stop_live();
}

std::shared_ptr<std::atomic<bool>> QuantStudioClient::request(const QJsonObject& req, Reply on_reply,
                                                              Progress on_progress, int timeout_ms) {
    auto opts = qs_client_base_options(req);
    opts.timeout_ms = timeout_ms;
    opts.stream_stdout = false; // progress is on stderr; the result is one stdout line
    auto token = std::make_shared<std::atomic<bool>>(false);
    opts.cancel_token = token;

    QPointer<QuantStudioClient> self(this);
    python::PythonRunner::StreamCallback on_line;
    if (on_progress) {
        on_line = [self, on_progress](const QString& line, bool is_stderr) {
            if (!self || !is_stderr || !line.startsWith(QLatin1String("PROGRESS ")))
                return;
            static const QRegularExpression re(QStringLiteral("^PROGRESS (\\d+)/(\\d+)"));
            const auto m = re.match(line);
            if (m.hasMatch())
                on_progress(m.captured(1).toInt(), m.captured(2).toInt());
        };
    }

    python::PythonRunner::instance().run_with_options(
        script(), {}, opts,
        [self, on_reply](const python::PythonResult& res) {
            if (!self)
                return;
            QJsonParseError pe{};
            const QJsonDocument doc = QJsonDocument::fromJson(res.output.toUtf8(), &pe);
            const QJsonObject obj = doc.isObject() ? doc.object() : QJsonObject{};
            if (res.success && obj.value(QStringLiteral("ok")).toBool()) {
                on_reply(true, obj, {});
                return;
            }
            QString err = obj.value(QStringLiteral("error")).toString();
            if (err.isEmpty())
                err = res.error.trimmed().isEmpty() ? QStringLiteral("Quant Studio engine failed") : res.error.trimmed();
            // keep the last few traceback lines readable in the console
            if (err.size() > 4000)
                err = err.right(4000);
            on_reply(false, obj, err);
        },
        on_line);
    return token;
}

void QuantStudioClient::start_live(const QJsonObject& req, Event on_event, Finished on_finished) {
    stop_live();
    auto opts = qs_client_base_options(req);
    opts.expect_json = false;       // a stream of JSON lines, not one payload
    opts.timeout_ms = 12 * 60 * 60 * 1000; // a session runs for at most a trading day and a half
    opts.max_output_bytes = 0;
    auto token = std::make_shared<std::atomic<bool>>(false);
    opts.cancel_token = token;
    live_cancel_ = token;
    const quint64 gen = ++live_generation_;

    QPointer<QuantStudioClient> self(this);
    auto on_line = [self, gen, on_event](const QString& line, bool is_stderr) {
        if (!self || gen != self->live_generation_)
            return;
        if (is_stderr) {
            QJsonObject ev{{"type", "stderr"}, {"msg", line}};
            on_event(ev);
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(line.toUtf8());
        if (doc.isObject())
            on_event(doc.object());
    };
    python::PythonRunner::instance().run_with_options(
        script(), {}, opts,
        [self, gen, on_finished, token](const python::PythonResult& res) {
            if (!self)
                return;
            if (gen == self->live_generation_)
                self->live_cancel_.reset();
            QString reason;
            if (token->load())
                reason = QStringLiteral("stopped");
            else if (!res.success)
                reason = res.error.trimmed().isEmpty() ? QStringLiteral("engine exited") : res.error.trimmed().right(600);
            else
                reason = QStringLiteral("finished");
            on_finished(reason);
        },
        on_line);
}

void QuantStudioClient::stop_live() {
    if (live_cancel_) {
        live_cancel_->store(true);
        live_cancel_.reset();
    }
}

} // namespace fincept::services
