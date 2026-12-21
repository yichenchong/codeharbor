#include "TerminalFactory.h"

#include <QBuffer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QTimer>
#include <QUuid>

#include <functional>

#include <utility>

#include "AgentStatusMonitor.h"
#include "CodeharbordClient.h"
#include "Ids.h"
#include "RpcTypes.h"
#include "SessionState.h"
#include "SshChannelDevice.h"
#include "SshConnectionPool.h"

namespace {

// The pane's tmux target is server-minted and validated there against tmux's
// own grammar, but it still reaches a remote shell as part of a command string,
// so it is interpolated with the same POSIX single-quote rule the hardened
// helpers use (see the identical rule in TerminalController.cpp and
// SessionBootstrap.cpp): wrap in single quotes and rewrite every embedded quote
// as '\'' so nothing can break out of the quoting.
// The attach command itself is NOT built here — TerminalController's own
// tmuxNewSessionCommand() produces it (SPEC 5.2).
QString shellSingleQuote(const QString& value)
{
    QString escaped = value;
    escaped.replace(QLatin1Char('\''), QLatin1String("'\\''"));
    return QLatin1Char('\'') + escaped + QLatin1Char('\'');
}

// A PTY with a zero dimension is not a size, it is a bug waiting to surface as
// an unusable remote window. A pane that has not been laid out yet has no real
// geometry to offer, so fall back to whatever the controller already recorded
// (a reconnect knows the pane size even when the caller does not) and only then
// to the conventional default.
constexpr int kDefaultColumns = 80;
constexpr int kDefaultRows = 24;

// Upper bound on how long the fire-and-forget kill channel may stay alive.
// The channel self-deletes on its own end-of-stream; if the SSH session dies
// mid-kill that signal may never arrive, so this bounds the wait before the
// one-shot object is reclaimed regardless.
constexpr int kKillWatchdogMs = 30000;

// Upload over exec, never the interactive PTY. The remote reader consumes
// exactly the announced length and confirms the file before its path is used.
class TerminalFileUpload final : public QObject {
public:
    using Completion = std::function<void(const QString&, const QString&)>;

    TerminalFileUpload(ch::SshConnectionPool* pool, ch::TerminalController* controller,
                       QList<QUrl> urls, QByteArray image, QString imageName,
                       Completion completion)
        : QObject(controller), m_channel(pool), m_urls(std::move(urls)),
          m_imageName(std::move(imageName)), m_complete(std::move(completion))
    {
        if (!m_imageName.isEmpty()) {
            m_image.setData(std::move(image));
            m_source = &m_image;
        }
        m_step.setSingleShot(true);
        m_timeout.setSingleShot(true);
        m_timeout.setInterval(30000);
        connect(&m_step, &QTimer::timeout, this, [this] { step(); });
        connect(&m_timeout, &QTimer::timeout, this, [this] { fail(); });
        connect(controller, &ch::TerminalController::transportChanged, this, [this] { fail(); });
        connect(controller, &ch::TerminalController::stateChanged, this, [this] { fail(); });
        connect(&m_channel, &QIODevice::readyRead, this, [this] {
            m_reply += m_channel.read(4 - m_reply.size());
            if (!QByteArrayLiteral("ok\n").startsWith(m_reply))
                fail();
        });
        connect(&m_channel, &QIODevice::readChannelFinished, this, [this] {
            if (m_done)
                return;
            if (m_remaining != 0 || m_reply != QByteArrayLiteral("ok\n")) {
                fail();
                return;
            }
            m_paths.append(m_remotePath);
            m_source->close();
            ++m_index;
            m_step.start(0);
        });
    }

    ~TerminalFileUpload() override { disconnect(&m_channel, nullptr, this, nullptr); }

    void start() { m_step.start(0); }

private:
    void step()
    {
        if (!m_source->isOpen()) {
            if (m_channel.isOpen())
                m_channel.closeChannel();
            if (m_index == (m_imageName.isEmpty() ? m_urls.size() : 1)) {
                finish(m_paths.join(u' '), {});
                return;
            }
            QString name = m_imageName;
            if (m_source == &m_file) {
                const QFileInfo info(m_urls.at(m_index).toLocalFile());
                name = info.fileName();
                if (!info.isFile()) {
                    finish({}, ch::TerminalFactory::tr("Could not read the file: %1").arg(name));
                    return;
                }
                m_file.setFileName(info.filePath());
            }
            if (!m_source->open(QIODevice::ReadOnly)) {
                finish({}, ch::TerminalFactory::tr("Could not read the file: %1").arg(name));
                return;
            }
            m_remaining = m_source->size();
            // The path must work as an unquoted shell word and as plain text in
            // an agent prompt. Never let a filename introduce terminal controls.
            for (qsizetype i = 0; i < name.size(); ++i) {
                const QChar c = name.at(i);
                if (!((c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z')
                      || (c >= u'0' && c <= u'9') || c == u'.' || c == u'_' || c == u'-'))
                    name[i] = u'_';
            }
            const QString dir = QStringLiteral("/tmp/codeharbor-drop-")
                                + QUuid::createUuid().toString(QUuid::WithoutBraces);
            m_remotePath = dir + u'/' + name;
            const QString script = QStringLiteral(
                "umask 077; mkdir %1 || exit 1; "
                "trap 'rm -f %2; rmdir %1' 0; "
                "head -c %3 > %2 && [ \"$(wc -c < %2)\" -eq %3 ] || exit 1; "
                "trap - 0; printf 'ok\\n'")
                .arg(dir, m_remotePath, QString::number(m_remaining));
            m_reply.clear();
            if (!m_channel.startExec(QStringLiteral("sh -c ") + shellSingleQuote(script))) {
                fail();
                return;
            }
            m_timeout.start();
        }

        if (m_remaining == 0)
            return; // Wait for the remote confirmation, including for empty files.
        char chunk[64 * 1024];
        const qint64 count = m_source->read(chunk, qMin<qint64>(sizeof(chunk), m_remaining));
        if (count <= 0 || m_channel.write(chunk, count) != count) {
            fail();
            return;
        }
        m_remaining -= count;
        m_timeout.start();
        if (m_remaining > 0)
            m_step.start(0);
    }

    void fail()
    {
        finish({}, ch::TerminalFactory::tr("Could not finish copying the files to the "
                                           "terminal host. No paths were pasted."));
    }

    void finish(const QString& paths, const QString& failure)
    {
        if (m_done)
            return;
        m_done = true;
        m_step.stop();
        m_timeout.stop();
        deleteLater(); // May be inside the SSH channel's read pump.
        m_complete(paths, failure);
    }

    ch::SshChannelDevice m_channel;
    QTimer m_step;
    QTimer m_timeout;
    QFile m_file;
    QBuffer m_image;
    QIODevice* m_source = &m_file;
    QList<QUrl> m_urls;
    QString m_imageName;
    Completion m_complete;
    QStringList m_paths;
    QString m_remotePath;
    QByteArray m_reply;
    qsizetype m_index = 0;
    qint64 m_remaining = 0;
    bool m_done = false;
};

QString resolutionKey(const QString& kind, const QString& devSessionId, const QString& identity)
{
    // Length-frame opaque values, and namespace the addressing modes. Neither
    // slashes nor prefix-looking data can collapse two different lookups.
    return kind + QLatin1Char(':') + QString::number(devSessionId.size())
        + QLatin1Char(':') + devSessionId + identity;
}

QString rowKey(const QString& devSessionId, const QString& terminalId)
{
    return resolutionKey(QStringLiteral("row"), devSessionId, terminalId);
}

} // namespace

namespace ch {

TerminalFactory::TerminalFactory(SshConnectionPool* pool, QObject* parent)
    : QObject(parent), m_pool(pool)
{
}

void TerminalFactory::stageDroppedFiles(TerminalController* controller, const QList<QUrl>& urls)
{
    for (const QUrl& url : urls) {
        if (!url.isLocalFile()) {
            emit filesStaged(controller, {}, tr("Only local files can be dropped."));
            return;
        }
    }
    stageFiles(controller, urls);
}

void TerminalFactory::stageClipboardImage(TerminalController* controller, const QString& dataUrl)
{
    constexpr auto kMaxImageBytes = 16 * 1024 * 1024;
    constexpr auto kMaxBase64 = (kMaxImageBytes + 2) / 3 * 4;
    const auto comma = dataUrl.indexOf(u',');
    const QStringView header(dataUrl.constData(), qMax<qsizetype>(0, comma));
    QString extension;
    if (header == u"data:image/png;base64")
        extension = QStringLiteral("png");
    else if (header == u"data:image/jpeg;base64")
        extension = QStringLiteral("jpg");
    else if (header == u"data:image/webp;base64")
        extension = QStringLiteral("webp");
    else if (header == u"data:image/gif;base64")
        extension = QStringLiteral("gif");

    if (!extension.isEmpty() && dataUrl.size() - comma - 1 <= kMaxBase64) {
        auto image = QByteArray::fromBase64Encoding(QStringView(dataUrl).sliced(comma + 1).toLatin1(),
                                                    QByteArray::AbortOnBase64DecodingErrors);
        if (image && !image.decoded.isEmpty() && image.decoded.size() <= kMaxImageBytes) {
            stageFiles(controller, {}, std::move(image.decoded),
                       QStringLiteral("clipboard.") + extension);
            return;
        }
    }
    emit error(controller, tr("Could not read the clipboard image. Supported formats: "
                              "PNG, JPEG, WebP and GIF, up to 16 MiB."));
}

void TerminalFactory::stageFiles(TerminalController* controller, const QList<QUrl>& urls,
                                 QByteArray image, const QString& imageName)
{
    if (!controller || controller->state() != TerminalState::Ready || !connected()) {
        emit error(controller, tr("Connect the terminal before copying files."));
        return;
    }
    if (m_fileUploads.contains(controller)) {
        emit error(controller, tr("Wait for the current file copy to finish."));
        return;
    }
    const QPointer<TerminalFactory> factory(this);
    auto* upload = new TerminalFileUpload(m_pool, controller, urls, std::move(image), imageName,
        [factory, controller](const QString& paths, const QString& failure) {
            if (factory) {
                factory->m_fileUploads.remove(controller);
                emit factory->filesStaged(controller, paths, failure);
            }
        });
    m_fileUploads.insert(controller, upload);
    connect(upload, &QObject::destroyed, this, [this, controller, upload] {
        if (m_fileUploads.value(controller) == upload)
            m_fileUploads.remove(controller);
    });
    upload->start();
    emit fileUploadStarted(controller);
}

TerminalController* TerminalFactory::create(QObject* owner)
{
    // Parented to the pane: destroyed with it (no leaked flush timer, buffers
    // or transport connections). With no pane to parent to, the factory itself
    // takes ownership rather than returning a free-floating QObject: this is a
    // Q_INVOKABLE, so an unparented return value would be handed to QML with
    // JavaScriptOwnership and collected at a moment nothing here controls,
    // while a C++ caller that ignored the default would simply leak it. Same
    // rule, and the same shape, as createBridge() below.
    auto* controller = new TerminalController(owner ? owner : this);

    // The controller bounds the silent part of an attach itself and moves the
    // pane to Error when the window expires (TerminalController::kAttachTimeoutMs).
    // It has no way to say WHY, though: error() is the only message channel the
    // pane's chrome listens to (src/qml/TerminalPaneView.qml onError), so the
    // sentence is minted here. Connected once at creation rather than per
    // attach(), so a pane that re-attaches does not accumulate handlers and
    // report the same stall several times.
    connect(controller, &TerminalController::attachTimedOut, this, [this, controller]() {
        const QString target = targetFor(controller);
        const int timeoutMs = controller->attachTimeoutMs();
        const QString waited = timeoutMs >= 1000
            ? QStringLiteral("%1 s").arg(timeoutMs / 1000)
            : QStringLiteral("%1 ms").arg(timeoutMs);
        emit error(controller,
                   target.isEmpty()
                       ? QStringLiteral("The remote terminal sent nothing for %1; "
                                        "the tmux attach did not complete. Try Retry.")
                             .arg(waited)
                       : QStringLiteral("The remote terminal sent nothing for %1; "
                                        "the tmux session %2 did not finish attaching. "
                                        "Try Retry.")
                             .arg(waited, target));
    });
    connect(controller, &TerminalController::stateChanged, this,
            [this, controller](TerminalState state) {
                const auto it = m_attached.constFind(controller);
                if (it == m_attached.constEnd() || it->serverId.isEmpty()
                    || it->devSessionId.isEmpty() || it->terminalId.isEmpty())
                    return;
                const QString serverId = it->serverId;
                const QString devSessionId = it->devSessionId;
                const QString terminalId = it->terminalId;
                QPointer<TerminalFactory> self(this);
                QPointer<TerminalController> pane(controller);
                // Begin observation before opening the PTY: its first redraw
                // can arrive synchronously from openPty(). Every terminal
                // outcome ends it, including remote EOF and attach timeout,
                // not only an explicit detach() from QML.
                if (m_agentMonitor) {
                    if (state == TerminalState::OpeningChannel)
                        m_agentMonitor->noteTerminalAttached(devSessionId, terminalId);
                    else if (!TerminalController::isLiveState(state))
                        m_agentMonitor->noteTerminalDetached(devSessionId, terminalId);
                }
                if (!self || !pane || pane->state() != state)
                    return;
                const auto current = m_attached.constFind(controller);
                if (current == m_attached.constEnd() || current->serverId != serverId
                    || current->devSessionId != devSessionId
                    || current->terminalId != terminalId)
                    return;
                emit terminalStateChanged(serverId, devSessionId, terminalId, state);
            });

    return controller;
}

TerminalBridge* TerminalFactory::createBridge(TerminalController* controller, QObject* owner)
{
    if (!controller)
        return nullptr;
    auto* bridge = new TerminalBridge(controller, owner ? owner : controller);
    const QPointer<TerminalController> pane(controller);
    connect(bridge, &TerminalBridge::clipboardImagePasted, this, [this, pane](const QString& dataUrl) {
        if (pane)
            stageClipboardImage(pane, dataUrl);
    });
    connect(bridge, &TerminalBridge::inputRejected, this, [this, pane]() {
        if (pane)
            emit error(pane,
                       QStringLiteral("Terminal input could not be sent completely. "
                                      "Part of it may have reached the remote program. "
                                      "Inspect the terminal before retrying."));
    });
    return bridge;
}

bool TerminalFactory::connected() const
{
    return m_pool && m_pool->state() == SshConnectionPool::State::Connected;
}

QString TerminalFactory::targetFor(TerminalController* controller) const
{
    const auto it = m_attached.constFind(controller);
    if (it == m_attached.constEnd() || it->targetServerId != m_serverId)
        return {};
    return it->target;
}

TerminalFactory::Attachment& TerminalFactory::entryFor(TerminalController* controller)
{
    auto it = m_attached.find(controller);
    if (it == m_attached.end()) {
        it = m_attached.insert(controller, Attachment{});
        // The key must never dangle: entries die with their pane.
        connect(controller, &QObject::destroyed, this, [this](QObject* dead) {
            const Attachment entry = m_attached.take(dead);
            if (entry.serverId.isEmpty() || entry.devSessionId.isEmpty()
                || entry.terminalId.isEmpty())
                return;
            QPointer<TerminalFactory> self(this);
            if (m_agentMonitor)
                m_agentMonitor->noteTerminalDetached(entry.devSessionId, entry.terminalId);
            if (!self)
                return;
            emit terminalStateChanged(entry.serverId, entry.devSessionId,
                                      entry.terminalId, TerminalState::Unloaded);
        });
    }
    return it.value();
}

void TerminalFactory::rememberTarget(TerminalController* controller, const QString& target)
{
    Attachment& entry = entryFor(controller);
    if (entry.target != target) {
        // A DIFFERENT session than the one this pane last aimed at, so nothing
        // is expected to be there and creating it is not a loss. This covers
        // both directions that matter: a pane retargeted at another terminal
        // (or another Dev Session), whose new session may legitimately not
        // exist yet, and a pane whose session the user KILLED on purpose —
        // kill() clears the recorded target, so the Connect that follows it
        // starts over here rather than announcing the very session the user
        // just destroyed.
        entry.confirmedCreatedSec = -1;
    }
    entry.target = target;
    entry.targetServerId = m_serverId;
}

void TerminalFactory::setAgentMonitor(AgentStatusMonitor* monitor)
{
    m_agentMonitor = monitor;
}

void TerminalFactory::setRpcClient(CodeharbordClient* client)
{
    m_rpc = client;
}

// Deliberately does NOT touch already-attached panes. tmux cannot repair the
// environment of a process that is already running, so the value reaches a pane
// the next time it is attached — which is exactly when a new daemon's path
// becomes relevant, because a reconnect re-attaches every pane.
void TerminalFactory::setControlSocket(const QString& socketPath)
{
    m_controlSocket = socketPath;
}

void TerminalFactory::setAgentSocket(const QString& socketPath)
{
    m_agentSocket = socketPath;
}

void TerminalFactory::beginResolution(TerminalController* controller, const QString& key)
{
    entryFor(controller);
    auto it = m_attached.find(controller);
    if (it == m_attached.end() || it->pendingResolveKey == key)
        return;
    it->pendingResolveKey = key;
    ++it->resolveGeneration;
    // A DIFFERENT key means the pane has been pointed at another terminal. Its
    // old channel may still be open and printing, and those bytes are no longer
    // attributable: not to the terminal the pane has left, and not to the one
    // whose answer has not arrived. Reporting stops until the new answer lands.
    const QString oldServerId = it->serverId;
    const QString oldDevSessionId = it->devSessionId;
    const QString oldTerminalId = it->terminalId;
    if (!oldServerId.isEmpty() && !oldDevSessionId.isEmpty()
        && !oldTerminalId.isEmpty()) {
        if (m_agentMonitor)
            m_agentMonitor->noteTerminalDetached(oldDevSessionId, oldTerminalId);
        emit terminalStateChanged(oldServerId, oldDevSessionId, oldTerminalId,
                                  TerminalState::Unloaded);
    }
    // The signal above is deliberately allowed to re-enter QML. Re-find the
    // entry and only clear the identity if the same request still owns it; a
    // re-entrant retarget may already have installed a newer identity.
    it = m_attached.find(controller);
    if (it == m_attached.end() || it->pendingResolveKey != key
        || it->serverId != oldServerId || it->devSessionId != oldDevSessionId
        || it->terminalId != oldTerminalId) {
        return;
    }
    QObject::disconnect(it->outputConnection);
    it->outputConnection = {};
    it->serverId.clear();
    it->devSessionId.clear();
    it->terminalId.clear();
    it->resolvedTarget.clear();
}

void TerminalFactory::clearAgentIdentity(TerminalController* controller)
{
    auto it = m_attached.find(controller);
    if (it == m_attached.end())
        return;
    const QString oldServerId = it->serverId;
    const QString oldDevSessionId = it->devSessionId;
    const QString oldTerminalId = it->terminalId;
    if (!oldServerId.isEmpty() && !oldDevSessionId.isEmpty()
        && !oldTerminalId.isEmpty()) {
        if (m_agentMonitor)
            m_agentMonitor->noteTerminalDetached(oldDevSessionId, oldTerminalId);
        emit terminalStateChanged(oldServerId, oldDevSessionId, oldTerminalId,
                                  TerminalState::Unloaded);
    }
    it = m_attached.find(controller);
    if (it == m_attached.end() || it->serverId != oldServerId
        || it->devSessionId != oldDevSessionId || it->terminalId != oldTerminalId) {
        return;
    }
    QObject::disconnect(it->outputConnection);
    it->outputConnection = {};
    it->serverId.clear();
    it->devSessionId.clear();
    it->terminalId.clear();
    it->resolvedTarget.clear();
}


void TerminalFactory::bindAgentIdentity(TerminalController* controller,
                                        const QString& devSessionId,
                                        const QString& terminalId,
                                        const QString& harness)
{
    if (!controller || devSessionId.isEmpty() || terminalId.isEmpty())
        return;
    Attachment& entry = entryFor(controller);
    const bool identityChanged = entry.serverId != m_serverId
        || entry.devSessionId != devSessionId || entry.terminalId != terminalId;
    if (identityChanged) {
        // beginResolution() already published Unloaded for an identity it
        // replaced. Keeping this branch free of another signal is deliberate:
        // terminalStateChanged may re-enter QML and invalidate m_attached
        // references while this bind is still installing its new identity.
        // Torn down and re-made rather than re-pointed. Re-pointing alone would
        // be enough for the forwarding below, which re-reads the identity on
        // every batch, but the connection is what carries the identity's
        // lifetime: leaving one behind on a re-bind is how a pane ends up
        // reporting each batch twice.
        QObject::disconnect(entry.outputConnection);
        entry.outputConnection = {};
        entry.serverId = m_serverId;
        entry.devSessionId = devSessionId;
        entry.terminalId = terminalId;
    }
    if (!entry.outputConnection) {
        // The identity is re-read from the entry on every batch rather than
        // captured, so a pane that loses its identity mid-flight (a retarget,
        // a failed re-resolution) stops reporting immediately instead of on the
        // next disconnect.
        entry.outputConnection =
            connect(controller, &TerminalController::outputReceived, this, [this, controller]() {
                if (!m_agentMonitor)
                    return;
                const auto it = m_attached.constFind(controller);
                if (it == m_attached.constEnd() || it->terminalId.isEmpty())
                    return;
                // The FACT of output, never a byte of it.
                m_agentMonitor->noteTerminalOutput(it->devSessionId, it->terminalId);
            });
    }
    // Which harness the pane runs decides whether the monitor derives anything
    // from that output at all, so it is registered here — with the answer that
    // produced the identity, and therefore before the pane can have attached or
    // printed anything under it.
    //
    // ch::AppController's workspace-refresh walk registers harnesses too. That
    // is NOT a duplicate of this and neither one can be dropped: this is the
    // only registration a pane resolved since the last refresh gets, and that
    // walk is the only one panes the user has never opened get — and the only
    // thing that re-registers anything after its own retainDevSessions()
    // eviction. setTerminalHarness is idempotent, so both running costs nothing.
    if (m_agentMonitor)
        m_agentMonitor->setTerminalHarness(devSessionId, terminalId, harness);
    if (identityChanged) {
        const auto it = m_attached.constFind(controller);
        if (it != m_attached.constEnd() && !it->serverId.isEmpty()) {
            emit terminalStateChanged(it->serverId, it->devSessionId, it->terminalId,
                                      controller->state());
        }
    }
}

QString TerminalFactory::tmuxKillSessionCommand(const QString& target)
{
    // Two layers, and BOTH are needed.
    //
    //  1. Shell quoting stops the target breaking out of the command string.
    //
    //  2. tmux's own `=` exact-match sigil stops it hitting the wrong SESSION.
    //     A bare `-t <name>` is a tmux TARGET, and tmux's target grammar falls
    //     back from an exact match to a prefix match and then to fnmatch — so
    //     `-t 'ch_a_t1'` happily kills `ch_a_t10` once `ch_a_t1` is gone, and a
    //     devSessionId of `*` (the ids come from server data) makes
    //     `-t 'ch_*_t1'` destroy whatever session it lands on. Verified against
    //     tmux 3.6: `kill-session -t 'ch_*_t1'` killed `ch_victim_t1`, while
    //     `-t '=ch_*_t1'` refused with "can't find session". The remote
    //     `tmux.*` RPC group already pins its targets this way
    //     (remote/src/tmux.ts killSession); this is the same rule for the
    //     client-side command.
    //
    // The sigil goes INSIDE the quotes: it is tmux syntax, not shell syntax.
    return QStringLiteral("tmux kill-session -t %1")
        .arg(shellSingleQuote(QLatin1Char('=') + target));
}

QString TerminalFactory::paneKey(const QString& devSessionId, const QString& paneName)
{
    return resolutionKey(QStringLiteral("legacy"), devSessionId, paneName);
}

void TerminalFactory::setWorkspace(WorkspaceDb* workspace)
{
    m_workspace = workspace;
}

bool TerminalFactory::workspaceReady() const
{
    return m_workspaceReady;
}

void TerminalFactory::setWorkspaceReady(bool ready)
{
    if (m_workspaceReady == ready)
        return;
    m_workspaceReady = ready;
    if (!ready) {
        // The peer has not been identified yet. Retain same-server answers,
        // but no completion from the retiring connection may authorize work.
        ++m_resolutionEpoch;
        m_resolving.clear();
        for (Attachment& entry : m_attached) {
            entry.pendingResolveKey.clear();
            ++entry.resolveGeneration;
        }
    }
    emit workspaceReadyChanged();
}

void TerminalFactory::setServerId(const QString& serverId)
{
    if (m_serverId == serverId)
        return;
    // Controllers can outlive the QML pane that is being replaced during a
    // profile switch. Remove their old server identity before changing the
    // factory's current id, so late stateChanged signals cannot be relabelled
    // as belonging to the new server.
    const QList<QObject*> controllers = m_attached.keys();
    for (QObject* object : controllers)
        clearAgentIdentity(static_cast<TerminalController*>(object));
    m_serverId = serverId;
    ++m_resolutionEpoch;
    // A remembered answer names rows on a SERVER — the tmux target AND the
    // `terminal_panes` row id the pane reports its agent state under. Carrying
    // either to another server would hand a pane something belonging to a
    // workspace it is no longer looking at: the target attaches it to (or
    // creates) a foreign shell, and the row id makes it report its output as
    // some other workspace's terminal. Both go together, because they are two
    // halves of one answer.
    m_resolved.clear();
    // Same reasoning for the lookups that are still on the wire: they were
    // asked of the PREVIOUS server, so their answers name rows that mean
    // nothing here and must not be cached (the callback in resolveTarget()
    // drops them for exactly that reason). Failing them now is what keeps the
    // panes waiting on them from waiting for ever: resolveTarget() promises an
    // answer for every call it accepted, and this is the one place that promise
    // could otherwise be broken. Remove ALL old flights before notifying any
    // caller: a callback may start a new lookup under another old key, and
    // iterating a key snapshot would then cancel that new request as well.
    const auto stale = std::exchange(m_resolving, {});
    for (auto it = stale.constBegin(); it != stale.constEnd(); ++it) {
        deliverResolution(it.key(), it.value(), QString(),
                          QStringLiteral("the workspace server changed while this "
                                         "terminal was being resolved"));
    }
}

ResolveTerminalPaneParams TerminalFactory::resolveParamsFor(const QString& serverId,
                                                            const QString& devSessionId,
                                                            const QString& paneName,
                                                            const QString& terminalPaneId,
                                                            const QString& workingDir)
{
    ResolveTerminalPaneParams params;
    params.serverId = ServerId{serverId};
    params.devSessionId = DevSessionId{devSessionId};
    if (!terminalPaneId.isEmpty()) {
        // Pure lookup on the row that IS this terminal. It was minted when the
        // layout leaf was created and a row id is never recycled, so there is
        // nothing to create here and nothing a reused label could confuse it
        // with. The slot label is deliberately NOT sent: the server would have
        // no use for it, and a caller reading this should not be able to
        // believe it is part of the question.
        params.id = TerminalId{terminalPaneId};
        return params;
    }
    // Legacy leaf: no row id was ever stored for it, so its slot label is the
    // historical key and the server does lookup-or-create in ONE call.
    // Deliberately not list-then-create: those are two round trips, and between
    // them another client can insert the very row this one is about to create.
    params.name = paneName;
    // Only meaningful when the row is created: `tmux new-session -c` roots a
    // session at creation and is ignored on attach, so an existing pane keeps
    // the directory it was born with.
    if (!workingDir.isEmpty())
        params.workingDirectory = workingDir;
    return params;
}

bool TerminalFactory::resolveTarget(TerminalController* controller,
                                    const QString& devSessionId,
                                    const QString& paneName,
                                    const QString& terminalPaneId,
                                    const QString& workingDir)
{
    QPointer<TerminalController> pane(controller);
    if (!pane)
        return false;
    if (devSessionId.isEmpty()
        || (terminalPaneId.isEmpty() && paneName.isEmpty())) {
        emit error(pane.data(), QStringLiteral("no Dev Session for this pane"));
        return false;
    }
    // A lookup and a create both travel over the same SSH session the PTY would
    // use, so refuse for the same reason attach() does. Inventing a target here
    // is exactly the bug this whole path replaces.
    if (m_workspace && !m_workspaceReady)
        return false; // normal identity handshake, not an attach failure
    if (!connected() || !m_workspace || m_serverId.isEmpty()) {
        emit error(pane.data(), QStringLiteral("no SSH connection"));
        return false;
    }

    const ResolveTerminalPaneParams params =
        resolveParamsFor(m_serverId, devSessionId, paneName, terminalPaneId, workingDir);
    // Row lookups are scoped by Dev Session on the server; the cache and
    // single-flight key must retain that scope too. Otherwise a stale layout
    // carrying another session's row id can bypass the server's ownership gate.
    // Addressing modes have distinct namespaces and opaque ids are length-framed.
    const bool byRow = !params.id.value.isEmpty();
    const QString key = byRow ? rowKey(devSessionId, params.id.value)
                              : paneKey(devSessionId, paneName);
    // Record which resolution this pane is now waiting on. NOTHING about its
    // agent-status identity is decided here: the pane's identity comes from
    // the server's ANSWER, and it is adopted in finishResolution() only if
    // this is still the resolution the pane is waiting on when that answer
    // arrives.
    // Binding at request start instead is how a pane retargeted mid-lookup ends
    // up reporting its old channel's bytes under the new pane's row id.
    beginResolution(pane.data(), key);
    if (!pane)
        return false;
    const auto pending = m_attached.constFind(pane.data());
    if (pending == m_attached.constEnd() || pending->pendingResolveKey != key)
        return false;
    const quint64 generation = pending->resolveGeneration;
    // Waiting list first, so the delivery below has somebody to deliver to and
    // a second caller for the same pane joins it instead of creating a second
    // row or receiving a duplicate targetResolved() signal. Waiting on the same
    // key from another pane is also one server request, but each controller is
    // listed only once.
    auto resolving = m_resolving.find(key);
    if (resolving != m_resolving.end()) {
        for (ResolutionWaiter& waiter : resolving.value()) {
            if (waiter.controller == pane) {
                waiter.generation = generation;
                return true;
            }
        }
        resolving.value().append({pane, generation});
        return true;
    }
    m_resolving.insert(key, Waiters{{pane, generation}});

    const ResolvedPane cached = m_resolved.value(key);
    const quint64 resolutionEpoch = m_resolutionEpoch;
    if (!cached.target.isEmpty()) {
        // Posted, never emitted inline: the caller (TerminalPaneView) assigns
        // its "resolving" flag from this function's RETURN value, and an answer
        // delivered before that assignment would be overwritten by it.
        const QString target = cached.target;
        QMetaObject::invokeMethod(
            this,
            [this, key, target, byRow, devSessionId, paneName, resolutionEpoch]() {
                if (m_resolutionEpoch != resolutionEpoch)
                    return;
                finishResolution(key, target, QString());
                // The row is re-reported from the CACHE too, not only from the
                // live round trip below, and that is what makes the backfill
                // retryable instead of one-shot.
                //
                // The report exists so the layout LEAF ends up holding the row
                // id; this factory holding it is not the point. A report that
                // did not land — the pane was closed while the answer
                // travelled, the layout was mid-load, the write was refused —
                // used to be the only one there would ever be, because every
                // later resolution of the same legacy label is answered from
                // here and said nothing about the row at all. The leaf then went
                // on naming its terminal by the recyclable slot label for the
                // rest of the process: the unsafe key this whole path exists to
                // retire. Re-reporting costs one signal and cannot double-write,
                // because ch::SessionLayouts::bindTerminalPaneRow() returns
                // immediately when the leaf already carries this id.
                //
                // Guarded exactly as the live path is: a pane addressed BY its
                // row id already knows the answer, so it has nothing to backfill.
                //
                // Re-read rather than captured, because setServerId() can drop
                // the whole cache while this call is queued — and a row id from
                // the previous server must not be written into anything.
                const ResolvedPane answer = m_resolved.value(key);
                if (m_resolutionEpoch == resolutionEpoch && !byRow
                    && !answer.terminalId.isEmpty())
                    emit paneRowResolved(devSessionId, paneName, answer.terminalId);
            },
            Qt::QueuedConnection);
        return true;
    }

    QPointer<TerminalFactory> self(this);
    m_workspace->resolveTerminalPane(
        params, [self, key, byRow, resolutionEpoch, devSessionId,
                 paneName](std::optional<TerminalPane> pane, std::optional<RpcError> err) {
            if (!self)
                return;
            // The answer names a row on the server the question was asked of.
            // setServerId() may have moved this factory to another one while it
            // was on the wire, in which case caching the target would hand a
            // pane a name from a workspace it is no longer looking at — and
            // setServerId() has already answered (and forgotten) every waiter
            // this key had, so there is nobody left to deliver to either.
            if (self->m_resolutionEpoch != resolutionEpoch)
                return;
            if (err) {
                self->finishResolution(key, QString(), err->message);
                return;
            }
            if (!pane || pane->tmuxTarget.isEmpty()) {
                // The server owns the mint and fills a missing target in the
                // same transaction, so this cannot happen against a codeharbord
                // of this generation. Reported rather than papered over: the
                // alternatives are a pane that silently attaches nothing, or a
                // client that starts minting names of its own again.
                self->finishResolution(
                    key, QString(),
                    QStringLiteral("the server returned this terminal without a tmux target"));
                return;
            }
            if (!TerminalController::isSafeTmuxTarget(pane->tmuxTarget)) {
                // The answer is data, and a target is a piece of tmux GRAMMAR:
                // one beginning `$`, `@` or `%` names an ID rather than a
                // session, and the `=` exact-match prefix every call site uses
                // does not suppress that. codeharbord validates what it mints
                // (isSafeTmuxTarget in remote/src/tmux.ts) and repairs stored
                // rows in the schema v3 migration, so this covers what that
                // cannot: a row written by an older daemon, and a server that
                // is not the one we think we are talking to. Failing the
                // resolution leaves the pane with no identity and no attach
                // authorisation, which is the right outcome — nothing is
                // silently retargeted at somebody else's session.
                self->finishResolution(
                    key, QString(),
                    QStringLiteral("the server returned an unusable tmux target (%1) for "
                                   "this terminal")
                        .arg(pane->tmuxTarget));
                return;
            }
            ResolvedPane answer;
            answer.target = pane->tmuxTarget;
            answer.terminalId = pane->id.value;
            // The row's owner as the SERVER states it, not the devSessionId the
            // question carried. They agree today — the lookup is scoped to a
            // Dev Session — but the answer is the authority on which Dev
            // Session the row it returned belongs to, and the identity a pane
            // reports its agent state under must come from the same place its
            // row id does. An answer missing either half yields no identity at
            // all (bindAgentIdentity refuses it), which is the right failure:
            // the pane still attaches, it just reports nothing.
            answer.devSessionId = pane->devSessionId.value;
            answer.harness = pane->harness;
            self->m_resolved.insert(key, answer);
            if (!byRow && !answer.terminalId.isEmpty()) {
                // Remember the answer under the row id too, so the backfill
                // this is about to trigger does not make the next attach pay
                // for a second round trip under the new key.
                self->m_resolved.insert(rowKey(answer.devSessionId, answer.terminalId), answer);
            }
            self->finishResolution(key, answer.target, QString());
            // AFTER the waiters have their target: the backfill republishes the
            // layout, and the pane should already be attaching by then.
            if (self && self->m_resolutionEpoch == resolutionEpoch && !byRow
                && !answer.terminalId.isEmpty())
                emit self->paneRowResolved(devSessionId, paneName, answer.terminalId);
        });
    return true;
}

void TerminalFactory::finishResolution(const QString& key, const QString& target,
                                       const QString& message)
{
    // Taken out of the map BEFORE anything is emitted: a pane that hears its
    // answer is free to call straight back into resolveTarget() (a retry after
    // a failure does exactly that), and it must start a new flight rather than
    // append to the list being drained.
    const Waiters waiters = m_resolving.take(key);
    deliverResolution(key, waiters, target, message);
}

void TerminalFactory::deliverResolution(const QString& key, const Waiters& waiters,
                                        const QString& target, const QString& message)
{
    const quint64 resolutionEpoch = m_resolutionEpoch;
    // The answer this key produced, which is also where the waiting panes'
    // agent-status identity comes from. Empty on a failure, and on the very
    // first delivery of a legacy lookup that the server answered without a row.
    const ResolvedPane answer = m_resolved.value(key);
    for (const ResolutionWaiter& request : waiters) {
        const QPointer<TerminalController> waiter = request.controller;
        const auto stillWaiting = [this, &key, &request, &waiter]() {
            const auto it = m_attached.constFind(waiter.data());
            return waiter && it != m_attached.constEnd()
                && it->pendingResolveKey == key
                && it->resolveGeneration == request.generation;
        };
        if (!stillWaiting())
            continue;
        // A previous waiter's callback may switch servers. Complete an old
        // request only if it was not replaced by a new one in the meantime.
        if (m_resolutionEpoch != resolutionEpoch) {
            emit targetResolved(waiter, QString());
            continue;
        }
        if (target.isEmpty()) {
            clearAgentIdentity(waiter);
        } else {
            if (auto current = m_attached.find(waiter.data());
                current != m_attached.end())
                current->resolvedTarget = target;
            bindAgentIdentity(waiter, answer.devSessionId, answer.terminalId,
                              answer.harness);
        }
        // Identity and error observers may detach or retarget the controller.
        if (!stillWaiting())
            continue;
        if (target.isEmpty() && !message.isEmpty())
            emit error(waiter, message);
        // Re-checked once, after everything above that can reach QML:
        // bindAgentIdentity() and error() both emit, and a pane is free to
        // close itself in response.
        if (!stillWaiting())
            continue;
        emit targetResolved(waiter, m_resolutionEpoch == resolutionEpoch ? target : QString());
    }
}

void TerminalFactory::noteHarnessChanged(const QString& terminalPaneId,
                                         const QString& harness)
{
    if (terminalPaneId.isEmpty())
        return;
    // Nothing below runs unless the value actually MOVED. The workspace refresh
    // calls this for every pane every time it runs — which is after every
    // mutation — and the work below re-announces the pane's attach. An attach
    // is what starts SPEC 6.6's clock over at "attached and silent", so doing
    // it on an unchanged pane would drag a Running pane back to Starting a few
    // times a minute and the sidebar would never settle. A no-op has to be a
    // no-op.
    bool changed = false;
    // An answer is remembered under its row id and, for a pane that was
    // addressed by its legacy slot label, under that label as well. Both copies
    // have to move together: whichever key the next resolution uses is the one
    // that will hand a rebind its harness.
    for (auto it = m_resolved.begin(); it != m_resolved.end(); ++it) {
        if (it->terminalId != terminalPaneId || it->harness == harness)
            continue;
        it->harness = harness;
        changed = true;
    }
    if (!changed || !m_agentMonitor)
        return;
    // Panes attached RIGHT NOW have already been registered under the old
    // value, and no rebind is coming for them until something else disturbs
    // them, so without this the change would not take effect until the next
    // reconnect. Re-stating the registration fixes that; re-stating the ATTACH
    // with it is what actually starts the clock, because a pane that has just
    // become generic has no attach on record — it was not generic when its
    // channel came up, so that attach was ignored, and the monitor treats
    // output from a pane it has not seen attach as belonging to nothing it is
    // watching. Only a pane holding a live channel qualifies, which is the same
    // condition the real attach path reports on.
    // Snapshotted before either call, for the reason finishResolution() gives:
    // both of these emit, anything they reach is free to attach or close a pane
    // on this factory, and a single insert rehashes m_attached and turns a held
    // iterator into a dangling read.
    struct LivePane {
        QString devSessionId;
        QString terminalId;
        bool attached;
    };
    QVector<LivePane> live;
    for (auto it = m_attached.constBegin(); it != m_attached.constEnd(); ++it) {
        auto* pane = static_cast<TerminalController*>(it.key());
        if (it->terminalId == terminalPaneId && !it->devSessionId.isEmpty())
            live.push_back({it->devSessionId, it->terminalId,
                            it->device && TerminalController::isLiveState(pane->state())});
    }
    for (const LivePane& pane : live) {
        if (!m_agentMonitor)
            return;
        m_agentMonitor->setTerminalHarness(pane.devSessionId, pane.terminalId, harness);
        if (!pane.attached || !m_agentMonitor)
            continue;
        m_agentMonitor->noteTerminalAttached(pane.devSessionId, pane.terminalId);
    }
}

bool TerminalFactory::attach(TerminalController* controller,
                             const QString& tmuxTarget,
                             const QString& workingDir,
                             int cols,
                             int rows)
{
    QPointer<TerminalController> pane(controller);
    if (!pane)
        return false;
    if (m_workspace && !m_workspaceReady)
        return false;
    if (!connected()) {
        emit error(pane.data(), QStringLiteral("no SSH connection"));
        return false;
    }
    if (tmuxTarget.isEmpty()) {
        // The pane has not been resolved against the server yet. Refused rather
        // than defaulted: every locally-plausible default is a name some other
        // pane may already be using.
        emit error(pane.data(), QStringLiteral("no tmux target for this pane"));
        return false;
    }
    if (!TerminalController::isSafeTmuxTarget(tmuxTarget)) {
        // The name is about to be used in TWO tmux positions that the shell
        // quoting below does nothing for: `new-session -s <target>`, where the
        // target is UNSHIELDED, and `set-option -t '=<target>:'`, where the `=`
        // exact-match prefix is not the complete shield it looks like — tmux
        // resolves an ID sigil before it looks a name up, so a target beginning
        // `$` selects the session holding THAT ID rather than the session with
        // that name (verified on tmux 3.6). Refused here, unconditionally,
        // rather than made safe: every name codeharbord mints passes, so the
        // only values this rejects are ones no pane should be attaching to.
        emit error(pane.data(),
                   QStringLiteral("the tmux target %1 is not a usable session name")
                       .arg(tmuxTarget));
        return false;
    }
    if (m_workspace) {
        const auto it = m_attached.constFind(pane.data());
        if (it == m_attached.constEnd() || it->resolvedTarget != tmuxTarget) {
            emit error(pane.data(), QStringLiteral("tmux target was not resolved by the server"));
            return false;
        }
    }

    // A re-attach must not leave the previous channel behind.
    detach(pane.data());
    if (!pane || pane->transport())
        return false;
    if (m_workspace && !m_workspaceReady)
        return false;
    if (m_workspace) {
        const auto it = m_attached.constFind(pane.data());
        if (it == m_attached.constEnd() || it->resolvedTarget != tmuxTarget)
            return false; // a detach observer retargeted this controller
    }

    // 0 from the caller means "the renderer has not reported a size yet". It
    // must NOT downgrade a size the pane already established: a reconnect that
    // arrives without geometry would otherwise snap a 200x60 pane back to 80x24.
    const int columns = cols > 0
        ? qMin(cols, TerminalBridge::kMaxDimension)
        : qMin(pane->columns() > 0 ? pane->columns() : kDefaultColumns,
               TerminalBridge::kMaxDimension);
    const int lines = rows > 0
        ? qMin(rows, TerminalBridge::kMaxDimension)
        : qMin(pane->rows() > 0 ? pane->rows() : kDefaultRows,
               TerminalBridge::kMaxDimension);

    // Shell-safe quoting, from the hardened SPEC 5.2 helper. Nothing about the
    // command is assembled here, and nothing about the TARGET is decided here.
    //
    // The pane's identity comes out of the attachment record — the ids the
    // SERVER reported for this pane — and is handed to the builder explicitly so
    // it can export them into the tmux session for the agent hooks (SPEC 6.4).
    // A pane that has not been resolved yet (tests without a workspace) has no
    // recorded identity, and empty ids clear inherited routing/provenance.
    QString paneDevSessionId;
    QString paneTerminalId;
    if (const auto it = m_attached.constFind(pane.data()); it != m_attached.constEnd()) {
        paneDevSessionId = it->devSessionId;
        paneTerminalId = it->terminalId;
    }
    const QString command = TerminalController::tmuxNewSessionCommand(
        tmuxTarget, workingDir, paneDevSessionId, paneTerminalId, m_controlSocket, m_agentSocket);

    // Record the tmux target BEFORE anything below can fail. targetFor() is
    // what kill() destroys, and it has to name the session THIS pane is now
    // pointing at. Left until after a successful open, a pane that was
    // retargeted at a different terminal (or a different Dev Session) and then
    // failed to open its channel would still answer kill() with the PREVIOUS
    // attach's target — and kill() would destroy a tmux session, processes and
    // all, belonging to a pane the user never touched.
    rememberTarget(pane, tmuxTarget);

    auto* device = new SshChannelDevice(m_pool, pane);
    QPointer<SshChannelDevice> deviceGuard(device);
    // Publish ownership before any lifecycle notification can cancel or
    // replace this attach. detach() must be able to find an opening channel.
    entryFor(pane).device = device;
    const quint64 attachEpoch = m_resolutionEpoch;
    const auto stillCurrent = [&]() {
        if (!pane || !deviceGuard || pane->transport() != device)
            return false;
        if (m_resolutionEpoch != attachEpoch || (m_workspace && !m_workspaceReady)) {
            detach(pane);
            return false;
        }
        return true;
    };
    connect(device, &SshChannelDevice::channelError, this,
            [this, pane](const QString& message) {
                if (pane)
                    emit error(pane, message);
            });

    // Bind BEFORE the PTY runs: tmux redraws the whole pane the moment it
    // attaches, and a controller wired up afterwards would miss that first
    // screenful. The Ready transition is also connected before startPty(), so
    // a synchronous first readyRead cannot leave the pane stuck attaching.
    pane->setTransport(device);
    if (!stillCurrent())
        return false;
    pane->setState(TerminalState::OpeningChannel);
    if (!stillCurrent())
        return false;
    connect(device, &QIODevice::readyRead, pane.data(), [pane]() {
        if (pane && (pane->state() == TerminalState::OpeningChannel
                     || pane->state() == TerminalState::AttachingTmux))
            pane->setState(TerminalState::Ready);
    });

    // Nothing is timed against our own clock here: the recreated-session check
    // below compares tmux's session_created against the value tmux itself
    // reported earlier for the same name, which is exact and needs no wall time
    // of ours (see probeForRecreatedSession).
    const bool started = openPty(device, columns, lines, command);
    if (!started) {
        const bool stillOurs = pane && pane->transport() == device;
        if (stillOurs)
            pane->setTransport(nullptr);
        if (deviceGuard)
            delete device;
        if (stillOurs && pane && !pane->transport())
            pane->setState(TerminalState::Error);
        // No second error() here on purpose. EVERY startPty() failure path in
        // SshChannelDevice emits channelError first (abortStart(), the
        // "channel already started"/"no SSH connection pool"/"could not open SSH
        // channel" refusals, and the built-without-libssh stub), and the
        // connection above has already forwarded that specific reason. A generic
        // "could not open a PTY channel for <target>" fired afterwards would
        // simply overwrite it in the pane's chrome, which shows the LAST message
        // it was given (src/qml/TerminalPaneView.qml onError).
        return false;
    }
    if (!stillCurrent())
        return false;

    // Record the geometry in the controller too: it is the only thing that
    // still knows the pane size when a reconnect opens a fresh PTY at the
    // channel default (SPEC 5.6). Costs one window-change request at attach.
    pane->resize(columns, lines);
    if (!stillCurrent())
        return false;
    // If startPty() already delivered the first bytes, the early readyRead
    // handler has promoted the pane. Do not regress that state back to
    // AttachingTmux.
    if (pane->state() == TerminalState::OpeningChannel)
        pane->setState(TerminalState::AttachingTmux);

    if (!stillCurrent())
        return false;

    // Did this attach silently CREATE the pane's session instead of finding it,
    // and had the pane ever had one to find? `tmux new-session -A` does both and
    // says which it did nowhere, so a pane whose remote session died comes back
    // as a brand new empty shell with the user's work gone and nothing on screen
    // to say so. Asked out of band, after the attach, exactly like the kill exec:
    // the pane is already up and working, and a diagnostic must never delay or
    // gate that.
    //
    // Asked on every attach, including the first. The first answer cannot report
    // anything — there is no earlier observation to compare it with — but it is
    // what RECORDS that this pane's session exists, and without that record any
    // later report would be an inference from "a channel came up once" rather
    // than something the host actually said.
    probeForRecreatedSession(pane.data(), tmuxTarget);
    return true;
}

bool TerminalFactory::openPty(SshChannelDevice* device, int cols, int rows,
                              const QString& command)
{
    return device->startPty(QStringLiteral("xterm-256color"), cols, rows, command);
}

void TerminalFactory::probeForRecreatedSession(TerminalController* controller,
                                               const QString& target)
{
    if (!m_rpc || target.isEmpty())
        return;
    QPointer<TerminalFactory> self(this);
    QPointer<TerminalController> pane(controller);
    const QString askedOf = m_serverId;
    const quint64 resolutionEpoch = m_resolutionEpoch;
    const QPointer<QIODevice> transport = pane ? pane->transport() : nullptr;
    // tmux.listSessions takes no parameters (remote/src/tmux.ts) and answers
    // with the whole listing; an empty one is a NORMAL host (no tmux, or no
    // server running) rather than a failure, which is the other reason nothing
    // here is ever reported as an error.
    m_rpc->call(QString::fromLatin1(rpc::kMethodListSessions), QJsonObject{},
                [self, pane, target, askedOf, resolutionEpoch, transport](QJsonValue result,
                                              std::optional<RpcError> error) {
                    if (!self || !pane || !transport || pane->transport() != transport
                        || self->m_resolutionEpoch != resolutionEpoch)
                        return;
                    if (error) {
                        // Logged rather than swallowed. This is the branch that
                        // fires when the connection is still unwell, which is
                        // exactly the situation a lost-pane report comes from, so
                        // "we could not ask" has to be distinguishable from "we
                        // asked and the session was fine". It is not an error the
                        // user must act on, hence info and not the error signal.
                        qInfo("terminal %s: could not ask the host which session "
                              "this pane attached to (%s)",
                              qUtf8Printable(target), qUtf8Printable(error->message));
                        return;
                    }
                    // The listing describes the host the question was asked of; a
                    // profile switch since then makes it an answer about somebody
                    // else's tmux server.
                    if (self->m_serverId != askedOf)
                        return;
                    // The pane must still be on this very session. A kill or a
                    // retarget while the question travelled would turn the notice
                    // into a report about a terminal the user has already left.
                    const auto found = self->m_attached.constFind(pane.data());
                    if (found == self->m_attached.constEnd() || found->target != target)
                        return;
                    const qint64 confirmed = found->confirmedCreatedSec;
                    // Wire shape: an array of TmuxSession objects carrying `name`
                    // and `created`, tmux's session_created as a UNIX timestamp in
                    // SECONDS (remote/src/rpc-types.ts). No entry for this target
                    // reports nothing and forgets nothing: the session may have
                    // died again since, and a diagnostic that cannot see the
                    // session cannot say anything about it — while what this pane
                    // already observed about the session it HAD stays true.
                    qint64 created = -1;
                    const QJsonArray sessions = result.toArray();
                    for (const QJsonValue& entry : sessions) {
                        const QJsonObject session = entry.toObject();
                        if (session.value(QStringLiteral("name")).toString() != target)
                            continue;
                        // A missing or unreadable field is no observation at all.
                        created = session.value(QStringLiteral("created")).toInteger(-1);
                        break;
                    }
                    if (created < 0) {
                        // tmux does not list this target at all, moments after an
                        // attach that believed it had one. Nothing can be CLAIMED
                        // from that — the session may have died again since, and
                        // this diagnostic cannot see what it cannot see — but it
                        // is the single most suspicious thing this probe can
                        // observe, so it is the last thing that should be silent.
                        // `confirmed` is included because "we had one and now the
                        // host lists none" is a different story from "we never
                        // saw one".
                        qInfo("terminal %s: the host lists no session under this "
                              "name (previously observed created %lld)",
                              qUtf8Printable(target),
                              static_cast<long long>(confirmed));
                        return;
                    }

                    // Record what the host said BEFORE reporting anything: the
                    // signal below re-enters QML, where anything is free to
                    // attach, retarget or close a pane on this factory, and this
                    // observation must not be lost to that. Re-found rather than
                    // written through the iterator above for the same reason
                    // every other write in this class re-finds: an insert from a
                    // re-entrant call rehashes m_attached.
                    if (auto it = self->m_attached.find(pane.data());
                        it != self->m_attached.end() && it->target == target) {
                        it->confirmedCreatedSec = created;
                    }

                    // THE VERDICT, and it rests on two things the HOST said
                    // rather than on anything this client inferred: a session of
                    // this name was observed alive at `confirmed`, and the session
                    // of this name alive now was created later than that. tmux
                    // never changes a session's creation time, so a later one is
                    // necessarily a different session under the same name — the
                    // one the pane was using ended, and everything running in it
                    // stopped with it.
                    //
                    // Nothing confirmed (`confirmed < 0`) means this pane has
                    // never been observed to have a session under this name, so
                    // there is no work it can claim was destroyed: a brand new
                    // pane, a first attach, and a pane whose earlier attach opened
                    // a channel but never got a tmux session out of it all land
                    // here and stay silent. An UNCHANGED creation time is the
                    // ordinary reconnect: the very same session, whatever either
                    // clock reads.
                    const bool replaced = confirmed >= 0 && created > confirmed;
                    // Recorded either way, and this is the whole reason it is
                    // here: when a user reports that a pane came back empty
                    // after a dropped network, the question is which of these
                    // two lines the log holds. Without it the incident leaves no
                    // trace at all — the notice is latched on a QML property, so
                    // a dismissed banner is indistinguishable from one that never
                    // appeared, and nothing else says whether the attach found
                    // the session or made a new one. One line per attach, at info
                    // level, so ch::LogBuffer keeps it in the in-app log.
                    if (replaced) {
                        qInfo("terminal %s: the remote session was REPLACED "
                              "(tmux created %lld, previously %lld)",
                              qUtf8Printable(target),
                              static_cast<long long>(created),
                              static_cast<long long>(confirmed));
                    } else if (confirmed >= 0) {
                        qInfo("terminal %s: re-attached to the SAME remote session "
                              "(tmux created %lld)",
                              qUtf8Printable(target),
                              static_cast<long long>(created));
                    } else {
                        qInfo("terminal %s: first sighting of this remote session "
                              "(tmux created %lld); nothing to compare it with yet",
                              qUtf8Printable(target),
                              static_cast<long long>(created));
                    }
                    if (replaced)
                        emit self->sessionRecreated(pane.data(), target);
                });
}

void TerminalFactory::detach(TerminalController* controller)
{
    QPointer<TerminalController> pane(controller);
    if (!pane)
        return;
    auto it = m_attached.find(pane.data());
    if (it == m_attached.end())
        return;
    it->pendingResolveKey.clear();
    ++it->resolveGeneration;

    QPointer<SshChannelDevice> device = it->device;
    it->device = nullptr;  // the target stays: kill() still needs it
    if (!device)
        return;

    // Close first so the controller sees the channel end and reports the drop,
    // then unbind and release the device.
    device->disconnect(this);  // no late channelError for a pane we just dropped
    device->closeChannel();

    // closeChannel() ends the read channel, which walks the controller's state
    // machine, which reaches the WebChannel bridge and the QML pane — and
    // anything there is free to call attach() straight back on THIS pane. If
    // it did, the controller is already bound to a brand new channel and the
    // steps below must not unbind or report that fresh pane as dropped.
    const bool stillOurs = pane && device && pane->transport() == device;
    if (device)
        device->deleteLater();
    if (!stillOurs || !pane)
        return;

    pane->setTransport(nullptr);
    // setTransport() can itself re-enter QML, so do not report a new channel
    // as disconnected after a replacement was installed.
    if (!pane || pane->transport())
        return;
    if (TerminalController::isLiveState(pane->state()))
        pane->setState(TerminalState::Disconnected);

    // SPEC 6.6 observation ENDS here: the client no longer has a channel to see
    // this pane's output on, so ch::AgentStatusMonitor must stop treating it as
    // locally observable. Left un-reported, a generic pane keeps `attached` set
    // forever, the fallback clock strands it at Idle two seconds after the user
    // switches Dev Session, and the sidebar reports a working session as done.
    //
    // Re-found rather than carried down from the iterator taken at the top of
    // this function: closeChannel() and setTransport() each walk the
    // controller's state machine into the WebChannel bridge and QML, and
    // anything there is free to attach or detach a pane on this factory, which
    // rehashes m_attached. The identity is COPIED out before the call for the
    // same reason — noteTerminalDetached() emits, and a slot may rehash the
    // hash the references would point into.
    //
    // Skipped outright if something above re-attached this pane: that pane has
    // a live channel and its own noteTerminalAttached() already recorded, and
    // reporting a detach for it would blind the monitor to a pane the user is
    // watching. Guarded BEFORE each dereference, like the attach path.
    if (!pane || pane->transport() || !m_agentMonitor)
        return;
    const auto entry = m_attached.constFind(pane.data());
    if (entry == m_attached.constEnd() || entry->terminalId.isEmpty())
        return;
    const QString devSessionId = entry->devSessionId;
    const QString terminalId = entry->terminalId;
    m_agentMonitor->noteTerminalDetached(devSessionId, terminalId);
}

void TerminalFactory::kill(TerminalController* controller)
{
    QPointer<TerminalController> pane(controller);
    if (!pane)
        return;
    // Read the target out BEFORE detaching, and re-find the entry afterwards
    // rather than holding the iterator across the call. detach() closes the
    // SSH channel, which drives the controller's state machine, which reaches
    // the WebChannel bridge and the QML pane; anything there is free to attach
    // or detach another pane on this factory.
    const QString target = targetFor(pane.data());
    const quint64 killEpoch = m_resolutionEpoch;
    if (!target.isEmpty() && m_workspace && !m_workspaceReady) {
        emit error(pane.data(),
                   QStringLiteral("the workspace identity is not ready; the tmux "
                                  "session was not killed"));
        return;
    }

    detach(pane.data());

    if (target.isEmpty())
        return;  // never attached: there is no remote session to destroy
    if (m_resolutionEpoch != killEpoch || (m_workspace && !m_workspaceReady)) {
        if (pane)
            emit error(pane.data(),
                       QStringLiteral("the workspace connection changed; the tmux "
                                      "session was not killed"));
        return;
    }
    if (!TerminalController::isSafeTmuxTarget(target)) {
        // Unreachable through attach(), which refuses such a target before it
        // is ever recorded — and kept anyway, because this is the call that
        // DESTROYS a session and `kill-session -t '=<target>'` is exactly the
        // command tmux's ID sigils defeat: a stored `$0` would kill whichever
        // session happens to hold that id, processes and all. The target is not
        // cleared, so nothing is silently forgotten either.
        emit error(pane.data(),
                   QStringLiteral("the tmux target %1 is not a usable session name; "
                                  "nothing was killed")
                       .arg(target));
        return;
    }
    if (!connected()) {
        // The target is deliberately KEPT. Forgetting it here (which is what
        // this used to do, unconditionally, before the command had even been
        // attempted) stranded the remote tmux session for good: targetFor()
        // went empty, so a later kill() on the same pane became a silent no-op
        // and the user's processes kept running on the server with nothing in
        // the UI able to name them again.
        if (pane)
            emit error(pane.data(),
                       QStringLiteral("no SSH connection: the tmux session %1 is still "
                                      "running and was not killed.")
                           .arg(target));
        return;
    }

    // Out-of-band on its own Exec channel: the pane's own PTY channel is the
    // thing being destroyed, so it cannot carry its own kill.
    //
    // channelError is deliberately NOT forwarded to error() from this channel,
    // unlike the PTY channel in attach(). This command is fire-and-forget: the
    // pane has already been told it was killed, and tmux writing "can't find
    // session" to stderr some milliseconds later (which is the expected outcome
    // when another client got there first) would replace that with an alarming
    // message about a pane that is gone anyway. The refusal below is reported,
    // because that one means the command never ran at all.
    auto* exec = new SshChannelDevice(m_pool, this);
    QPointer<SshChannelDevice> execGuard(exec);
    connect(exec, &SshChannelDevice::readChannelFinished, exec, &QObject::deleteLater);
    const bool started = exec->startExec(tmuxKillSessionCommand(target));
    if (!started) {
        // The target is kept here too: the command never ran, so the session is
        // still there and Retry has to be able to name it.
        if (pane)
            emit error(pane.data(),
                       QStringLiteral("could not kill the tmux session %1").arg(target));
        if (execGuard)
            delete exec;
        return;
    }

    // The command is on its way, so the pane may forget its target: nothing is
    // left to kill twice. Re-find rather than carried across detach() and
    // startExec(), both of which emit signals that reach QML, where anything is
    // free to attach another pane on this factory. Only clear the entry if it
    // still names the target this invocation actually sent; a re-entrant
    // attach() may have installed a different, live target in the meantime.
    if (auto it = m_attached.find(pane.data()); it != m_attached.end()
        && it->target == target && it->targetServerId == m_serverId) {
        it->target.clear();
        it->targetServerId.clear();
        it->resolvedTarget.clear();
    }

    // Watchdog: the self-deletion above is driven ONLY by the channel's own
    // readChannelFinished(). If the SSH session dies mid-kill that end-of-stream
    // may never come, and the channel would then live until the factory itself
    // is destroyed (app exit). A single-shot timer PARENTED to the channel
    // deletes it after a bounded wait, so the timer itself cannot leak either.
    // Whichever of {finished, timeout} fires first deletes the channel; because
    // the timer is a child it is destroyed with it, which cancels the other.
    if (!execGuard)
        return;
    auto* watchdog = new QTimer(exec);
    watchdog->setSingleShot(true);
    connect(watchdog, &QTimer::timeout, exec, &QObject::deleteLater);
    watchdog->start(kKillWatchdogMs);
}

} // namespace ch
