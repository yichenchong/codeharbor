#pragma once

#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringConverter>

namespace ch {

class TerminalController;

// The Qt WebChannel face of one terminal pane (SPEC 5.1): the object the
// trusted xterm.js page (src/web/terminal) talks to, registered under the
// WebChannel object name "terminal" by src/qml/TerminalPaneView.qml.
//
// Why this exists instead of exposing TerminalController directly: WebChannel
// can only publish SLOTS, INVOKABLES, PROPERTIES and SIGNALS, and it cannot
// call a JS function at all. TerminalController's API is a plain C++ API
// (sendInput takes bytes, visibility is setViewVisible, output arrives as
// flushReady) — none of it is reachable from, or shaped like, the
// TerminalBridge/TerminalHost contract in src/web/terminal/src/index.ts. This
// class is the translation, and nothing more:
//
//   JS -> C++ (the TerminalBridge interface) ....... the slots below
//   C++ -> JS (the TerminalHost callbacks) ......... the signals below
//     write(data, bytes)        -> host.write(data, bytes)
//     connectionStateChanged(s) -> host.setConnectionState(s)
//     clearRequested()          -> host.clear()
//
// Output crosses as text, so the raw PTY bytes are decoded with a STATEFUL
// UTF-8 decoder: TerminalController flushes on a size/time threshold (SPEC 5.5)
// and will happily cut a multi-byte sequence in half, which a per-batch
// QString::fromUtf8() would turn into replacement characters mid-glyph.
//
// FLOW CONTROL (the second argument of write(), and notifyOutputConsumed()):
// the controller only runs a bounded distance ahead of the renderer
// (ch::TerminalController::kMaxUnacknowledgedBytes) and retains the rest, so
// the page has to say when it has actually consumed something. It cannot count
// that itself in the unit the controller buffers in — it holds decoded text,
// not PTY bytes, and re-encoding would drift on output that is not valid UTF-8
// — so write() carries the byte weight of the batch and the page echoes it back
// through notifyOutputConsumed(). Bytes whose batch decoded to nothing (a
// multi-byte sequence split across two flushes) are carried forward onto the
// next batch that does produce text, so every emitted byte is accounted for
// exactly once.
//
// The renderer only exists once the page has mounted, so the controller is put
// in the SPEC 5.4 hidden state at construction. ready(visible) explicitly adopts
// the incoming renderer's visibility; output stays retained until it is visible,
// then replays in order under the controller's credit window.
//
// SECURITY (the bridge is the page's ONLY reach into C++): WebChannel publishes
// every SLOT *and* every Q_INVOKABLE, so both the slots below AND
// requestClear() are callable by whatever is running in that WebEngineView (the
// published surface is pinned byte for byte by
// tst_terminalfactory bridgeExposesNoRemoteTargetingSlots). The surface is
// deliberately tiny and target-free. There is no attach, no kill, no
// tmux-target or working-directory argument anywhere on it — a pane's remote
// target is chosen by the QML host through ch::TerminalFactory, which the page
// cannot see. What is left is the renderer's own view state (input bytes into
// THIS pane's PTY, its geometry, its visibility, its mount handshake, and how
// much output it has consumed). An image pasted into this pane can be staged
// on its terminal host, but the page supplies the bytes, not a local clipboard
// read request, remote path, or target. It can also request a validated
// HTTP(S) URL in the system browser, never navigate the privileged view.

class TerminalBridge : public QObject {
    Q_OBJECT
    // Current ch::TerminalState as a string, so the page can render the status
    // strip immediately instead of waiting for the next transition.
    Q_PROPERTY(QString connectionState READ connectionState NOTIFY connectionStateChanged)
    // Geometry the renderer last reported, so the QML pane can attach the PTY
    // at the real size instead of the 80x24 fallback (0 until it reports).
    Q_PROPERTY(int columns READ columns NOTIFY geometryChanged)
    Q_PROPERTY(int rows READ rows NOTIFY geometryChanged)
    Q_PROPERTY(quint64 inputGeneration READ inputGeneration NOTIFY inputGenerationChanged)
public:
    // Upper bound on a renderer-reported dimension. The value crosses the wire
    // as an SSH window-change and sizes a grid on the remote host, so it may
    // not be whatever a page felt like sending. 2048 is far past any real
    // display (an 8K panel at a 5 px cell is ~1536 columns) and still bounds
    // the remote allocation.
    static constexpr int kMaxDimension = 2048;

    explicit TerminalBridge(TerminalController* controller, QObject* parent = nullptr);
    ~TerminalBridge() override;

    TerminalController* controller() const;
    QString connectionState() const;
    // True once the page reported its renderer mounted (ready()).
    bool rendererReady() const;
    int columns() const;
    int rows() const;
    quint64 inputGeneration() const;

    // App side (menu/command palette): drop the renderer's visible screen
    // buffer. Purely a view operation — the remote pane is untouched, so it
    // costs nothing that WebChannel also publishes it to the page: a page that
    // calls it clears the screen it is itself drawing.
    Q_INVOKABLE void requestClear();

public slots:
    // ---- the TerminalBridge contract (called by the page) ----
    // Every chunk carries the generation observed when its input was queued.
    // False stops the remaining paste: a prefix may already have been sent.
    bool sendInput(const QString& data, quint64 generation);
    void pasteClipboardImage(const QString& dataUrl, quint64 generation);
    // Input the RENDERER produced as raw bytes rather than as text, carried as
    // base64 in the QString a WebChannel slot can take.
    //
    // WHY a second slot instead of sendInput(): xterm emits a mouse report as a
    // binary event whenever the negotiated encoding is the default X10 one,
    // because that encoding writes the column and the row as single bytes which
    // can exceed 0x7f (see src/web/terminal/src/index.ts, and CoreMouseService's
    // triggerBinaryEvent in @xterm/xterm). Those bytes cannot survive
    // sendInput(): the QString it takes is encoded as UTF-8 here, so a 0xAB
    // column would reach the PTY as 0xC2 0xAB — one click at the wrong column
    // plus a stray byte on the remote program's input.
    //
    // A malformed payload is REFUSED rather than partially written: it can only
    // mean the page and this slot disagree about the encoding, and writing
    // whatever survived a lenient decode would type bytes the user never
    // produced into their shell.
    //
    // Ordering with sendInput() is the PAGE's responsibility and is kept there:
    // both slots are fed from the single input queue in
    // src/web/terminal/src/input.ts, so a report cannot overtake the keystrokes
    // queued ahead of it.
    bool sendBinaryInput(const QString& base64, quint64 generation);
    // OSC 8 destinations are untrusted even after a deliberate user click.
    // Accept only absolute HTTP(S) URLs without credentials.
    void openWebLink(const QString& address);
    // Bounded: see kMaxDimension. Anything at or below it is passed through
    // untouched, including the non-positive values an unmounted renderer
    // reports (the controller rejects those).
    void resize(int cols, int rows);
    // Reports what the RENDERER (or the QML pane) can currently show. It is
    // only half of the controller's visibility: the other half is whether a
    // renderer exists at all — see applyVisibility().
    void notifyViewVisible(bool visible);
    // The renderer finished consuming a batch write() handed it, and reports
    // back the byte weight that batch carried. See the FLOW CONTROL note above:
    // this is what releases the controller's next batch.
    //
    // SECURITY: unvalidated on purpose beyond the controller's own clamping.
    // The number is not a length, an index, or an allocation size — it only
    // moves this pane's own flow-control credit. A page that lies loosens or
    // tightens the backpressure on the terminal it is already rendering and
    // nothing else; the memory bound that survives either way is the
    // controller's rolling buffer.
    void notifyOutputConsumed(int bytes);
    // Mount handshake with the new renderer's current visibility. A page whose
    // first intersection is not known yet passes false, including on reload.
    void ready(bool visible);

signals:
    void clipboardImagePasted(const QString& dataUrl);
    // ---- the TerminalHost callbacks (consumed by the page) ----
    // `bytes` is how many PTY bytes `data` was decoded from, to be echoed back
    // through notifyOutputConsumed() once the renderer has consumed it.
    void write(const QString& data, int bytes);
    void connectionStateChanged(const QString& state);
    void inputGenerationChanged();
    // Unlike a property update (batched by WebChannel), this signal precedes
    // output from the replacement PTY, including its terminal-query replies.
    void inputTransportChanged(quint64 generation);
    void clearRequested();

    // The RENDERER reported a new cols x rows. Not part of the page contract;
    // the QML pane uses it to attach at the right size.
    //
    // FOOTGUN: src/qml/TerminalPaneView.qml answers this signal by calling
    // attachNow(). It must therefore stay a report of what the PAGE asked for
    // and nothing else. In particular it must NOT be re-broadcast from geometry
    // the C++ side records itself: TerminalFactory::attach() sizes the
    // controller as part of attaching, so a bridge that relayed every
    // controller-side size change would re-enter attach() from inside attach().
    void geometryChanged();

    // Nonfatal input refusal. A prefix may already have reached the peer;
    // the factory reports it in pane chrome without replaying any input.
    void inputRejected();

private:
    void onFlushReady(const QByteArray& batch);
    // Push `m_viewVisible && m_rendererReady` at the controller.
    //
    // BOTH conjuncts are required, and the second one is the load-bearing part:
    // "visible" on the controller means "there is a renderer listening to
    // write(), so stop retaining output and emit it" (SPEC 5.4). A page that has
    // not finished mounting has connected NO handler to write(), so anything
    // emitted at it is gone for good — it is not in the controller's rolling
    // buffer either, because the controller already handed it over.
    //
    // notifyViewVisible() alone cannot decide this: it has a caller that speaks
    // before the page exists. src/qml/TerminalPaneView.qml reports the QML
    // item's own visibility (onVisibleChanged), and a pane that is hidden and
    // shown again while Chromium is still loading the bundle would otherwise
    // flip the controller visible and throw away the whole first screenful tmux
    // drew — leaving a blank terminal until the user presses a key.
    void applyVisibility();

    // Weak: the controller is owned by the pane and may outlive or predecease
    // the bridge depending on teardown order.
    QPointer<TerminalController> m_controller;
    QStringDecoder m_decoder{QStringDecoder::Utf8};
    // Byte weight of batches whose decode produced no text yet (the tail of a
    // multi-byte sequence split across two flushes), waiting to be charged to
    // the next write() that does carry text. Without this the page could never
    // acknowledge those bytes and the controller's credit would leak away one
    // truncated glyph at a time.
    int m_undeliveredBytes = 0;
    bool m_rendererReady = false;
    quint64 m_inputGeneration = 0;
    // Last visibility reported by the page or the QML pane. True by default:
    // a pane is shown unless something says otherwise, and QML only reports on
    // a CHANGE, so the initial "visible" report never arrives.
    bool m_viewVisible = true;
};

} // namespace ch
