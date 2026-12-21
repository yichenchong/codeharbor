#pragma once

#include "CodeharbordClient.h"
#include "AgentStatusMonitor.h"
#include "TmuxActivityPoller.h"
#include "Ids.h"
#include "SessionsModel.h"
#include "WorkspaceDb.h"
#include "WorkspaceTypes.h"
#include "UiStateStore.h"
#include "AppSettings.h"
#include "ServerProfiles.h"
#include "SessionLayouts.h"
#include "ViewerCommandService.h"
#include "SessionBootstrap.h"
#include "SshConnectionPool.h"
#include "LogBuffer.h"

#include <QObject>
#include <QHash>
#include <QPair>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>
#include <functional>
#include <optional>

namespace ch {

class EditorFactory;
class TerminalFactory;


// Top-level application controller (SPEC 4.1, workstream U). Owns the client
// workspace repository (WorkspaceDb over the injected CodeharbordClient), the
// headless sidebar SessionsModel, and the client-local UiStateStore, and exposes
// async workspace mutations to QML as Q_INVOKABLEs. Every mutation is a
// WorkspaceDb round-trip; on success the sidebar model is refreshed from the
// authoritative server state, on RpcError the `error` signal carries the
// server-forwarded message verbatim (SPEC 10.3).
class AppController : public QObject {
    Q_OBJECT
    Q_PROPERTY(ch::SessionsModel* sessionsModel READ sessionsModel CONSTANT)
    Q_PROPERTY(ch::LogBuffer* logBuffer READ logBuffer CONSTANT)
    Q_PROPERTY(ch::UiStateStore* uiState READ uiState CONSTANT)
    // User preferences (the Settings window). Client-local, created with the
    // controller and alive for its whole life, so QML may bind straight to
    // `app.settings.<name>` without a null check.
    Q_PROPERTY(ch::AppSettings* settings READ settings CONSTANT)
    Q_PROPERTY(QString serverId READ serverId WRITE setServerId NOTIFY serverIdChanged)
    // Unlike serverId (retained for reconnect), this is usable only after the
    // current wire's server.info has been accepted. Recovery scopes use it.
    Q_PROPERTY(QString acceptedServerId READ acceptedServerId NOTIFY acceptedServerIdChanged)
    // Connection surface (workstream U integration). These are null until
    // setConnection() injects them, so a test constructing a bare AppController
    // keeps working exactly as before.
    Q_PROPERTY(ch::ServerProfiles* serverProfiles READ serverProfiles NOTIFY connectionChanged)
    Q_PROPERTY(ch::SessionLayouts* layouts READ layouts NOTIFY connectionChanged)
    Q_PROPERTY(QString connectionState READ connectionState NOTIFY connectionStateChanged)
    Q_PROPERTY(QString connectionError READ connectionError NOTIFY connectionStateChanged)
    Q_PROPERTY(QString sshDiagnostics READ sshDiagnostics NOTIFY connectionDiagnosticsChanged)
    Q_PROPERTY(QString activeSessionId READ activeSessionId NOTIFY activeSessionChanged)
    Q_PROPERTY(QString activeSessionRepoRoot READ activeSessionRepoRoot NOTIFY activeSessionChanged)
    // Null until setViewerCommands() injects it (main.cpp), so a test building a
    // bare AppController keeps working and QML binds through a null guard.
    Q_PROPERTY(ch::ViewerCommandService* viewerCommands READ viewerCommands
                   NOTIFY viewerCommandsChanged)

public:
    // Empty settingsPath uses the native production store. An explicit path
    // keeps embedded/test object graphs off native user settings.
    explicit AppController(CodeharbordClient* client, QObject* parent = nullptr,
                           QString settingsPath = QString());
    ~AppController() override;

    SessionsModel* sessionsModel() const { return m_sessionsModel; }
    UiStateStore* uiState() const { return m_uiState; }
    AppSettings* settings() const { return m_settings; }
    LogBuffer* logBuffer() const { return m_logBuffer; }

    QString serverId() const { return m_serverId.value; }
    QString acceptedServerId() const
    {
        return !m_identityPending && m_acceptedServerId == m_serverId.value
            ? m_acceptedServerId : QString();
    }
    void setServerId(const QString& serverId);

    // Wire the live agent-status monitor (SPEC 6.4) whose per-terminal state is
    // merged into the sidebar on every rebuild. Ownership stays with the caller
    // (the orchestrator/main.cpp). Passing nullptr is safe and disables the
    // merge. Connects the monitor's agentStateChanged/unseenChanged signals to
    // applyAgentStateUpdate() so a live agent event re-derives the badges from
    // the last known workspace tree and pushes them incrementally (a targeted
    // dataChanged(), not a full model reset).
    void setAgentMonitor(AgentStatusMonitor* monitor);
    // Wire the per-pane terminal factory (workstream T). Ownership stays with
    // main.cpp. TerminalFactory reports only server-resolved terminal_panes
    // identities; AppController keeps the current server's state map and
    // merges it into each authoritative workspace row without inventing
    // client-side terminal identities. This controller also owns its server-id
    // and workspaceReady handoff: only accepted server.info plus the completed
    // layout-context switch may release terminal resolution/attachment.
    void setTerminalFactory(TerminalFactory* factory);

    // Wire the per-pane editor factory (workstream E). Ownership stays with the
    // caller (main.cpp); nullptr is safe. Lets adoptServerIdentity() forward the
    // server's recovery directory (server.info.recoveryDir) so crash-recovery
    // snapshots land under a server-chosen path (SPEC 11.3).
    void setEditorFactory(EditorFactory* factory);

    // Wire the viewer control channel (SPEC 4.3): the seam an AI agent running
    // in a terminal pane drives this window's viewer panes through. Ownership
    // stays with main.cpp; nullptr is safe and leaves `app.viewerCommands` null,
    // which is exactly what the QML Connections block guards on.
    //
    // AppController does not act on the commands itself — it has no viewer tree.
    // It only PUBLISHES the service so Main.qml, which owns the region and the
    // layout facade, can answer them.
    void setViewerCommands(ViewerCommandService* commands);
    ViewerCommandService* viewerCommands() const { return m_viewerCommands; }

    // Inject the connection spine. Ownership stays with main.cpp; any of these
    // may be null (tests). Mirrors setAgentMonitor's injection style rather than
    // widening the constructor, so existing construction sites are untouched.
    void setConnection(SshConnectionPool* pool, SessionBootstrap* bootstrap,
                       ServerProfiles* profiles, SessionLayouts* layouts);

    ServerProfiles* serverProfiles() const { return m_profiles; }
    SessionLayouts* layouts() const { return m_layouts; }
    QString connectionState() const { return m_connectionState; }
    QString connectionError() const { return m_connectionError; }
    QString sshDiagnostics() const;
    QString activeSessionId() const { return m_activeSessionId; }
    QString activeSessionRepoRoot() const;

    // The repository the client talks to; SessionLayouts is built over this.
    WorkspaceDb* workspaceDb() const { return m_db.get(); }

    // Connect to a stored profile. The serverId is then taken from the SERVER
    // (server.info), never from the local profile id: workspace rows are keyed
    // by it on the remote side, so a client-minted id would orphan the user's
    // real groups/sessions whenever a profile was re-added or a second machine
    // connected. Explicit connects retire the previous visible workspace before
    // dialing, but preserve its remembered session. Workspace edits wait for
    // the new wire's server.info; automatic reconnect keeps its existing panes.
    Q_INVOKABLE void connectToProfile(QString profileId);
    Q_INVOKABLE void disconnectServer();

    // Install the release matching THIS client onto the server behind
    // `profileId` (empty means the profile the connect surface is on: the
    // active one), then connect to it. This is the user-facing "update the
    // server" action, and the only one that replaces a remote installation the
    // client did not create — the connect path deliberately leaves those alone.
    //
    // Implemented as "arm the bootstrap, then run the ordinary connect", which
    // is what gives it the host-key prompt, the credential prompt, the progress
    // reporting, the cancellation handling and the wire-and-verify tail for
    // free. A session that is up is dropped first: the service about to be
    // overwritten is the one serving it.
    Q_INVOKABLE void upgradeRemoteService(QString profileId = QString());

    // Answer a hostKeyPrompt. Accepting trusts the key and retries the connect;
    // there is no nested event loop anywhere in this flow (the first attempt is
    // refused, the user decides, and we reconnect), so the UI can never be
    // re-entered mid-handshake. A call with no prompt outstanding is ignored:
    // a stale sheet must not be able to declare a live connection disconnected.
    Q_INVOKABLE void resolveHostKey(bool accept);
    Q_INVOKABLE QVariantMap savedKnownHosts() const;
    Q_INVOKABLE QString forgetKnownHost(const QString& host);
    // Answer a credentialPrompt with the secret the user typed. `kind` keeps a
    // private-key passphrase separate from a server password, so the former is
    // never accidentally offered to password authentication. Empty cancels;
    // the secret is used for exactly one attempt and never logged.
    Q_INVOKABLE void submitCredential(QString secret, QString kind);
    void submitCredential(QString secret);

    // Oldest codeharbord this client can drive. 4 is where `server.info` began
    // reporting `serverId` (SPEC 3.5); 5 is where the workspace group gained
    // `workspace.resolveTerminalPane`, without which no terminal pane can learn
    // which remote tmux session is its own (SPEC 5.2); 6 is where that call
    // began addressing a pane by its `terminal_panes` row id, which is what the
    // layout leaf now carries and what every terminal here asks with; 7 is where
    // the transport gained the viewer control channel (viewer.command /
    // viewer.commandResult), which is the only path an agent in a terminal pane
    // has to this client's viewer panes — a v6 server binds no control socket, so
    // every pane command an agent issued would be accepted by its own tooling
    // and then vanish; 8 is where the tmux group gained `tmux.paneActivity`,
    // which is the only way this client learns anything at all about a Dev
    // Session it is not attached to — against a v7 server every generic-harness
    // pane the user is not looking at reports Unknown forever, since
    // ch::TmuxActivityPoller's request is refused and nothing else can speak
    // for a detached pane; 9 adds workspace.ensureInitialLayout, which creates
    // the first layout and its terminal identities atomically. Older servers
    // cannot safely initialize a new Dev Session with this client. 10 requires
    // the actual agent-event socket so tmux children cannot route through a
    // stale master environment. This is the RPC compatibility version, not the
    // SQLite schema migration version. See adoptServerIdentity().
    static constexpr int kMinimumServerSchemaVersion = 10;

    // Make a Dev Session current: loads both region layouts and remembers it so
    // the next launch reopens the same session.
    Q_INVOKABLE void activateSession(QString devSessionId);

    // Pure mapping from the nested WorkspaceDb read shape to the flat sidebar
    // model rows. Subtitle is the basename of the session's repositoryRoot;
    // terminal status is left empty here (live terminal state is owned by the
    // terminal workstream and merged separately).
    static QVector<GroupRow> toGroupRows(const QVector<GroupNode>& nodes);

    // Reload the sidebar from the server for the current serverId.
    Q_INVOKABLE void refresh();

    // Group mutations.
    Q_INVOKABLE void createGroup(QString name);
    Q_INVOKABLE void renameGroup(QString id, QString name);
    Q_INVOKABLE void setGroupCollapsed(QString id, bool collapsed);
    // Destroys the group's Dev Sessions with it, and therefore also kills the
    // remote tmux sessions of every terminal pane those Dev Sessions own — see
    // deleteSession() for why destroying a row is the one path that kills.
    Q_INVOKABLE void deleteGroup(QString id);
    // Count the sessions in the last authoritative tree, including rows hidden
    // by client-local pin/archive filters. The group confirmation uses this
    // before issuing the destructive RPC.
    Q_INVOKABLE int sessionCountForGroup(const QString& id) const;
    Q_INVOKABLE void reorderGroups(QStringList orderedIds);
    // Session mutations.
    Q_INVOKABLE void createSession(QString groupId, QString name, QString repoRoot);
    Q_INVOKABLE void renameSession(QString id, QString name);
    Q_INVOKABLE void setSessionPinned(QString id, bool pinned);
    Q_INVOKABLE void archiveSession(QString id);
    Q_INVOKABLE void unarchiveSession(QString id);
    Q_INVOKABLE void duplicateSession(QString id);
    Q_INVOKABLE void moveSession(QString id, QString groupId, int position);
    // Destroys the Dev Session's panes and layouts, and kills the remote tmux
    // sessions of its terminal panes (SPEC 4.4). That is the one deviation from
    // "nothing but the pane's own close button kills": every other path leaves
    // the pane's row behind with its server-minted target in it, so the session
    // can be re-attached later, whereas a deleted row can never name its
    // session again and would strand it running for ever. WHICH sessions are
    // killed is the server's answer, not this client's guess: the delete
    // reports the targets it destroyed (WorkspaceDb::DeleteCallback).
    Q_INVOKABLE void deleteSession(QString id);
    Q_INVOKABLE void reorderSessions(QString groupId, QStringList orderedIds);
    // Terminal pane mutations.
    //
    // Set a terminal pane's harness (SPEC 6.6). `harness` must be one of the
    // four wire values or "" for a plain shell, which is the pane opting out of
    // the output-activity clock; anything else is refused through `error` rather
    // than sent, because the server would take an unknown string and the monitor
    // would then never match it.
    // On success refresh() re-reads the tree, and its harness walk is what
    // re-registers the pane with the agent monitor.
    Q_INVOKABLE void setTerminalPaneHarness(QString terminalPaneId, QString harness);
    // The harness currently stored for a pane, from the last authoritative
    // tree. Empty for a pane with no harness AND for one this tree does not
    // know: the caller is QML asking about a pane that may have been closed by
    // another client, which is a question, not a programming error.
    Q_INVOKABLE QString terminalPaneHarness(const QString& terminalPaneId) const;

signals:
    void serverIdChanged();
    void acceptedServerIdChanged();
    void error(QString message);
    void refreshed();
    void connectionChanged();
    // The viewer control service was injected (or withdrawn). Its own lifetime is
    // main.cpp's, so this fires at most once in production; QML re-evaluates the
    // `enabled:` guard on its Connections block from it.
    void viewerCommandsChanged();
    void connectionStateChanged();
    void connectionDiagnosticsChanged();
    void activeSessionChanged();
    // An UNKNOWN host key was presented (a CHANGED key is refused outright by
    // the pool and never reaches here — SPEC 12.1). Answer with resolveHostKey().
    // `fingerprint` is for DISPLAY and is in OpenSSH's own form,
    // "SHA256:<base64 of the SHA-256 of the key, unpadded>", so the user can
    // compare it character for character with `ssh-keygen -lf` output.
    void hostKeyPrompt(QString host, QString keyType, QString fingerprint);
    // default keys could not authenticate `user` on `host`. `prompt` names the
    // requested credential and `kind` is `keyPassphrase` or `password`.
    // Answer with submitCredential().
    void credentialPrompt(QString user, QString host, QString prompt,
                          QString kind);

private:
    // Emit `error` from an optional RpcError; returns true when an error was
    // present (caller should not treat the op as successful).
    bool reportIfError(const std::optional<RpcError>& err);
    bool canMutateWorkspace();

    // Build the sidebar rows from the last successful list() result cached in
    // m_lastNodes, merging live per-terminal agent state from m_agentMonitor
    // (the source of truth), so neither a workspace refresh nor an agent
    // transition ever wipes the other's contribution to the badges.
    QVector<GroupRow> computeRows() const;

    // Structural refresh: rebuild computeRows() into a full model reset. Called
    // on every successful workspace refresh.
    void rebuildRows();

    // Incremental refresh: recompute rows and push per-terminal state into the
    // model in place, emitting a targeted dataChanged() only for rows whose
    // aggregate state changed. Wired to the monitor's agent events so a status
    // flip does not reset (and re-create) the whole sidebar.
    void applyAgentStateUpdate();

    // A live agent named its harness for a pane (AgentStatusMonitor::
    // harnessObserved). Store it — through setTerminalPaneHarness(), the same
    // mutation the pane's gear control uses — ONLY when the pane's stored
    // harness is exactly "generic".
    //
    // That is the whole overwrite rule, and each arm is deliberate:
    //   * "generic" means "an agent, adapter unknown", which is also what a
    //     freshly minted pane gets, so a real adapter name is a strict upgrade;
    //   * an EMPTY harness is the user's "plain shell": they have said this pane
    //     is not an agent, so nothing may relabel it on their behalf. Note what
    //     that does and does not mean — it bars OUTPUT from being read as
    //     activity (SPEC 6.6) and bars this write; it does not gag the wire. A
    //     real event naming the pane is still displayed, exactly as it was
    //     before autodetection existed;
    //   * a different explicit adapter is the user's answer to this exact
    //     question, and an observation does not outrank it.
    // A user who deliberately chose "Generic agent" is indistinguishable from
    // the mint default and will be upgraded. That is accepted: the alternative
    // is a schema column to record which of two identical values was meant, for
    // a distinction with no observable consequence beyond this one upgrade.
    // A pane the CURRENT tree does not list cannot be judged yet: the bridge
    // can deliver an agent's first event before workspace.list() has answered,
    // and an observation is reported only when the observed harness CHANGES, so
    // dropping that first one would lose the detection until the agent switched
    // harness — which for a normal session never happens. Such an observation is
    // parked in m_pendingObservedHarness instead and judged against the next
    // authoritative tree.
    void adoptObservedHarness(const QString& devSessionId,
                              const QString& terminalPaneId, const QString& harness);

    // Apply every parked observation against the freshly loaded tree, then
    // forget the ones it settles. `liveTerminalIds` is the tree's own pane index,
    // already built by the caller for the terminal-state retain walk.
    void drainPendingObservedHarnesses(
        const QHash<QString, QSet<QString>>& liveTerminalIds);

    // The pane's stored harness, or nullopt when the current tree does not list
    // the pane at all. terminalPaneHarness() flattens both to an empty string,
    // which is ambiguous here: an empty harness is also "plain shell".
    std::optional<QString> lookupTerminalPaneHarness(const QString& terminalPaneId) const;
    void persistTerminalPaneHarness(QString terminalPaneId, QString harness);
    void setAcceptedServerId(QString serverId);

    // The name to blame in a kill-failure message: the Dev Session's or the
    // group's own name from the last authoritative tree, falling back to the id
    // when this client has never seen that row. Presentation only — the targets
    // themselves come from the server's delete result and never from this tree.
    QString sessionLabel(const QString& devSessionId) const;
    QString groupLabel(const QString& groupId) const;

    // Kill the remote sessions the SERVER reported it destroyed, one
    // tmux.killSession per target (SPEC 4.4). `subject` is what the user
    // deleted, for the message below.
    //
    // The targets are never derived from m_lastNodes: that is a snapshot of our
    // last read, and a pane another client created or retargeted since then is
    // destroyed by the same delete. Killing from the snapshot would miss it and
    // strand exactly the orphan this exists to prevent, so the server reports
    // what it destroyed (WorkspaceDb::DeleteCallback) and this kills that.
    //
    // Called only after the server has CONFIRMED the deletion, so a failure
    // here cannot and must not undo anything: it is reported through `error`,
    // naming the subject and the target, and left for the user to clean up by
    // hand. Nothing is retried — the row is already gone, so a retry has no
    // state to work from and the daemon's kill is idempotent anyway.
    void killReportedTerminals(const QStringList& tmuxTargets,
                               const QString& subject);

    // Build a WorkspaceDb callback that, once the async response arrives, is a
    // no-op if this controller was already destroyed or its workspace context
    // was superseded, emits `error` verbatim on a current RpcError, and otherwise
    // reloads the sidebar from authoritative server state. `Payload...` matches
    // the callback's leading result argument: empty
    // for an OkCallback, one std::optional<T> for a typed-result callback (the
    // payload is ignored — refresh() always re-reads the full tree).
    template <typename... Payload>
    std::function<void(Payload..., std::optional<RpcError>)> refreshOnSuccess()
    {
        QPointer<AppController> self(this);
        const quint64 generation = m_workspaceGeneration;
        return [self, generation](Payload..., std::optional<RpcError> err) {
            if (!self || generation != self->m_workspaceGeneration)
                return;
            if (self->reportIfError(err))
                return;
            self->refresh();
        };
    }

    CodeharbordClient* m_client = nullptr;
    std::unique_ptr<WorkspaceDb> m_db;
    SessionsModel* m_sessionsModel = nullptr;
    UiStateStore* m_uiState = nullptr;
    AppSettings* m_settings = nullptr;
    // One transient buffer is shared by the Qt message handler and the remote
    // connection signals. It is owned by the controller so every QML graph and
    // every headless test sees the same history, including messages emitted
    // while the log sheet is closed.
    LogBuffer* m_logBuffer = nullptr;
    ServerId m_serverId;
    QString m_acceptedServerId;
    // Monotonic stamp so a stale (out-of-order) refresh result never overwrites
    // a newer one; see refresh().
    quint64 m_refreshGeneration = 0;
    // Server switches may be superseded synchronously by model/layout signals.
    quint64 m_serverGeneration = 0;
    // Mutations and multi-call delete cleanup belong to one server/connect
    // context, even when a signal synchronously switches to another one.
    quint64 m_workspaceGeneration = 0;
    // Live agent-status monitor (SPEC 6.4), not owned; set via setAgentMonitor.
    // QPointer turns null if the caller destroys its monitor before this
    // controller, so a late rebuild cannot dereference a dead observer.
    QPointer<AgentStatusMonitor> m_agentMonitor;
    // The tmux.paneActivity poller (SPEC 6.6), OWNED: it is a pure collaborator
    // of this controller — the controller already holds the RPC client to ask
    // with and the authoritative tree that says which Dev Sessions are worth
    // asking about — and nothing outside needs to reach it. It is what makes a
    // Dev Session the user is NOT looking at report its agent status at all:
    // that session's panes are destroyed and their PTYs detached, so the only
    // remaining evidence lives on the host. Its activityObserved is wired to
    // AgentStatusMonitor::noteRemoteActivity in setAgentMonitor().
    TmuxActivityPoller* m_activityPoller = nullptr;
    // The agent-facing viewer control seam, published to QML as
    // `app.viewerCommands`. QPointer for the same reason the monitor is one:
    // main.cpp owns it and may outlive or predecease this controller.
    QPointer<ViewerCommandService> m_viewerCommands;
    // Per-pane terminal lifecycle reported by TerminalFactory. The outer key is
    // the server's Dev Session id and the inner key is the server's
    // terminal_panes row id; both are cleared on a server switch so an old
    // profile can never repaint a new profile's sidebar.
    QHash<QString, QHash<QString, TerminalState>> m_terminalStates;
    QPointer<TerminalFactory> m_terminalFactory;
    // Per-pane editor factory (workstream E), not owned; set via
    // setEditorFactory. Receives the server's recovery directory on connect.
    //
    // QPointer for the same reason as the connection spine below: main.cpp
    // declares EditorFactory AFTER this controller, so it is destroyed BEFORE
    // it, and the only dereference happens inside an async server.info callback
    // that can in principle still be dispatched during teardown. A QPointer
    // reads back null there instead of dangling.
    QPointer<EditorFactory> m_editorFactory;
    // Cache of the most recent successful list() tree, so rebuildRows() can
    // re-derive rows (and re-merge agent state) without another server round-
    // trip when an agent event arrives.
    QVector<GroupNode> m_lastNodes;
    // Retained rows are not authority for automatic harness adoption until this
    // wire's accepted identity has produced a fresh workspace.list.
    bool m_workspaceSnapshotReady = false;

    // Observations that arrived before any tree could judge them: Dev Session id
    // -> terminal pane id -> observed harness. Nested rather than keyed by a
    // joined string because an id is only required to be non-blank (see
    // isEventIdentifier in events.ts and AgentEvent.h), so any separator chosen
    // could appear inside one and a split would route the observation to the
    // wrong pane or to none. Bounded by the panes that have spoken, and emptied
    // by the next authoritative tree: an entry is settled (adopted or discarded)
    // the moment a tree either lists the pane or proves, by listing its Dev
    // Session without it, that the pane is gone.
    QHash<QString, QHash<QString, QString>> m_pendingObservedHarness;

    // --- connection spine (injected, not owned) ---
    //
    // QPointer, not raw: main.cpp declares SessionLayouts and ServerProfiles
    // AFTER this controller (SessionLayouts is built over our WorkspaceDb), so
    // they are destroyed BEFORE it. Nothing dereferences them during that
    // window today, but a raw pointer makes that a property of the exact
    // declaration order in main() rather than of this class; a QPointer reads
    // back null instead of dangling, which is what the `if (m_layouts)` guards
    // everywhere already assume.
    QPointer<SshConnectionPool> m_pool;
    QPointer<SessionBootstrap> m_bootstrap;
    QPointer<ServerProfiles> m_profiles;
    QPointer<SessionLayouts> m_layouts;

    // Last pool transcript already copied into m_logBuffer. The pool exposes a
    // whole bounded string rather than per-line signals, so this suffix guard
    // avoids duplicating old lines on every diagnosticLogChanged notification.
    QString m_lastSshDiagnostics;
    void setConnectionState(const QString& state, const QString& error = QString());
    void syncSshDiagnostics();
    // Ask the SERVER for its identity and adopt it as serverId (see
    // connectToProfile), then restore the last active session.
    void adoptServerIdentity();
    // A reply and any deferred refusal belong to one wire only. Replacing the
    // connection or beginning a newer identity lookup retires that work.
    quint64 m_identityGeneration = 0;
    // A wired SSH/RPC transport alone does not establish the workspace identity.
    bool m_identityPending = false;
    // A user connect chain is distinct from the server.info lookup: bootstrap
    // state changes advance the latter while the same connect is still active.
    quint64 m_connectGeneration = 0;
    // Refuse a server we are wired to but cannot drive (too old, or one that
    // reports no identity): report `message`, then drop the link and land on
    // `failed`. Both callers run INSIDE a CodeharbordClient response callback
    // and the teardown drops that very client's transport, so the disconnect is
    // deferred by one event-loop turn.
    void refuseServer(const QString& message, quint64 generation);
    void restoreActiveSession();
    // Is `devSessionId` present in the last authoritative tree we read?
    bool sessionExists(const QString& devSessionId) const;
    // Is the session present but archived in the last authoritative tree?
    bool sessionIsArchived(const QString& devSessionId) const;
    // The active Dev Session vanished from the authoritative tree (deleted
    // here, archived here, or by another client): forget it everywhere it is
    // remembered. Returns true when it actually dropped one, so the caller can
    // emit activeSessionChanged exactly ONCE for the whole refresh rather than
    // thrashing it.
    bool dropActiveSessionIfGone();
    // Send the existing workspace.updateSession archived field, report errors
    // through the common helper, and refresh from authoritative state.
    void updateSessionArchived(QString id, bool archived);
    // Tear down the active-session context: the id and both SessionLayouts
    // region trees. `forget` also drops the remembered session for THIS server,
    // which is right when the session is GONE and wrong when it is merely
    // unreachable (a disconnect must still reopen it on the next connect).
    // Deliberately does NOT emit; callers coalesce activeSessionChanged.
    void clearActiveSession(bool forget);
    // The whole connect attempt. `acceptedFingerprint` is the single host key
    // the user approved for THIS attempt (empty for a first attempt); the
    // secrets for the attempt come from m_credentials, the chain's store.
    void startConnect(const QString& profileId, QString acceptedFingerprint);
    // Install the pool's host-key and credential policies for ONE attempt.
    // `acceptedFingerprint` and the two secrets are captured by value inside the
    // two callbacks, so each is spendable exactly once and cannot outlive the
    // attempt: startConnect() re-installs the same pair with every argument
    // EMPTY as soon as connectAndWire() returns. That re-install is what stops
    // a secret libssh never asked for (a passphrase offered to a host that only
    // does password auth, say) from sitting in the pool's callback for the rest
    // of the process, and stops an approval the attempt never reached the key
    // check to spend from arming the next connect to an unrelated host.
    //
    // The two secrets are separate parameters, never one value with a "kind":
    // the callback picks by the kind libssh asked for, so a private-key
    // passphrase has no path to password authentication.
    void installPoolCallbacks(QString acceptedFingerprint,
                              QString keyPassphrase, QString password);

    // Everything the user has supplied for the connect chain in flight.
    //
    // A chain used to carry ONE secret, which cannot satisfy a server that
    // requires a key AND a password (OpenSSH `AuthenticationMethods
    // publickey,password`): the passphrase is spent on the very attempt that
    // discovers a password is also wanted, so the retry carrying the password
    // would arrive with the key locked again and the chain could never
    // complete. Both secrets therefore live here for the length of the chain —
    // and only that long: clear() runs on success, on outright failure, on
    // cancellation and on disconnect. They are never written anywhere, never
    // reach ServerProfiles/QSettings, and never enter the SSH diagnostic log.
    //
    // The `asked` flags are what bound the prompt chain: a kind is put to the
    // user at most once, so answering the passphrase request with "use
    // password" cannot be met with the passphrase request all over again, and a
    // chain is at most two credential prompts long.
    struct CredentialChain {
        QString keyPassphrase;
        QString password;
        bool askedKeyPassphrase = false;
        bool askedPassword = false;

        void clear()
        {
            keyPassphrase.clear();
            password.clear();
            askedKeyPassphrase = false;
            askedPassword = false;
        }
    };

    QString m_connectionState = QStringLiteral("disconnected");
    QString m_connectionError;
    // A connect-time failure held back while an attempt is in flight, because it
    // may turn out to be the EXPECTED host-key refusal rather than a fault.
    QString m_heldConnectError;
    QString m_activeSessionId;
    quint64 m_activeSessionGeneration = 0;
    // Guards against a second connect being started while one is in flight or a
    // host-key decision is pending. Stays set across the prompt: the attempt is
    // not over until resolveHostKey() answers it.
    bool m_connecting = false;
    // True only while WE are tearing the session down, so the pending-call
    // failures that teardown necessarily causes are not painted as faults.
    bool m_tearingDown = false;
    QString m_pendingProfileId;
    // Fingerprint of the unknown key the CURRENT attempt was refused over; the
    // pair below is the (host, keyType) shown alongside it. Non-empty together
    // with m_connecting means "a prompt we raised is outstanding".
    QString m_pendingFingerprint;
    QPair<QString, QString> m_pendingHostKeyInfo;
    // The host key the user approved for the attempt CHAIN in flight. A chain
    // is one m_connecting window: refuse -> ask -> retry, possibly twice (host
    // key, then credential). The approval has to outlive the single retry that
    // consumed it, because a connect refused at the AUTH stage never got as far
    // as persisting the key it just accepted — without this the user would be
    // asked to re-approve the same host key after typing their password.
    // Cleared with m_connecting, so it never spans two user-initiated connects.
    QString m_approvedFingerprint;
    // The in-flight attempt asked for a password/passphrase and was refused so
    // the user could be prompted. These four describe the OUTSTANDING request
    // only; the secrets themselves live in m_credentials.
    bool m_credentialRequested = false;
    QString m_credentialUser;
    QString m_credentialLabel;
    SshConnectionPool::CredentialKind m_credentialKind =
        SshConnectionPool::CredentialKind::KeyPassphrase;
    // Secrets gathered so far in the chain in flight; see CredentialChain.
    CredentialChain m_credentials;
};

} // namespace ch
