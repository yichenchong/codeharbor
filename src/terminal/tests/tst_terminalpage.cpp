// Gate for the packaged xterm.js page (SPEC 5.1) inside the REAL terminal pane.
//
// Everything under test here is production: src/qml/TerminalPaneView.qml loaded
// from the CodeHarbor module's qrc, the ch::TerminalFactory that mints its
// controller and bridge, a REAL QWebChannel, and the REAL bundle embedded at
// qrc:/codeharbor/web/terminal/index.html. No SSH is involved — the remote half
// is the live gate's job (tst_liveterminalfactory); what this proves is the
// half that was missing entirely: that a pane actually renders a terminal and
// that bytes cross the bridge in BOTH directions.
//
// Four claims, each one a regression that would otherwise ship silently:
//   1. the renderer's initial size reaches C++ (a pane whose PTY is stuck at
//      the channel default is unusable, and the handshake is easy to lose),
//   2. C++ -> JS works: a lifecycle state lands in the page's status strip and
//      output lands in xterm's screen,
//   3. JS -> C++ works: a keystroke in the terminal reaches the controller's
//      transport,
//   4. the right mouse button belongs to the application: it opens the page's
//      own menu, that menu is unaffected by pointer movement, Escape closes it,
//      and none of it reaches the remote side. The menu it replaces was tmux's,
//      drawn inside the terminal grid, which closed again on every movement.
//
// Labelled `live` and QSKIPs (rather than fails) when the box cannot host
// WebEngine at all — the same rule as tst_webengine_headless, since that is a
// property of the machine, not of this code.

#include "AgentStatusMonitor.h"
#include "CodeharbordClient.h"
#include "Ids.h"
#include "SessionBootstrap.h"
#include "SessionState.h"
#include "SshConnectionPool.h"
#include "TerminalBridge.h"
#include "TerminalController.h"
#include "TerminalFactory.h"
#include "ViewerModel.h"
#include "ViewerProfiles.h"
#include "WorkspaceDb.h"
#include "WorkspaceTypes.h"

#include <QtTest/QtTest>

#include <cmath>

#include <QBuffer>
#include <QByteArray>
#include <QClipboard>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QMimeData>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QStandardPaths>
#include <QString>
#include <QTemporaryDir>
#include <QUrl>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QVariant>
#include <QtQuick/QQuickWindow>
#include <QtQuickControls2/QQuickStyle>
#include <QtWebEngineQuick/QtWebEngineQuick>

#include <memory>
#include <optional>

using ch::SshConnectionPool;
using ch::TerminalController;
using ch::TerminalFactory;
using ch::TerminalState;

namespace {

// Chromium's first start (zygote + renderer) is slow on a cold cache.
constexpr int kPageLoadTimeoutMs = 60000;
constexpr int kProbeTimeoutMs = 20000;

QString privateProfileRoot(const QTemporaryDir& directory)
{
    if (!directory.isValid())
        qFatal("could not create private terminal browser profile storage");
    return directory.path();
}

// Thin host: it owns nothing but a Loader, because the pane under test is the
// REAL src/qml/TerminalPaneView.qml from the CodeHarbor module's qrc — the same
// URL the shipped binary resolves. `terminalFactory` and `viewers` arrive as
// context properties exactly as main.cpp supplies them, so the WebChannel
// registration, the privileged profile and the bundle URL are production code.
constexpr auto kShellQml = R"QML(
import QtQuick
import QtQuick.Window
import QtWebEngine

Window {
    id: win
    width: 900
    height: 500
    visible: true
    color: "#11111b"

    property string jsResult: ""
    property bool jsFinished: false

    Loader {
        id: paneLoader
        objectName: "paneLoader"
        anchors.fill: parent
    }

    // `terminalPaneId` is the pane's identity: the id of its row in the
    // server's `terminal_panes` table. A pane without one has nothing safe to
    // attach to and deliberately waits, so the live case mints a real row and
    // passes it here — which is exactly the shape production builds a pane in.
    function openPane(devSessionId, terminalId, workingDir, terminalPaneId) {
        paneLoader.setSource("qrc:/qt/qml/CodeHarbor/TerminalPaneView.qml",
                             { paneId: terminalId, devSessionId: devSessionId,
                               terminalId: terminalId, workingDir: workingDir,
                               terminalPaneId: terminalPaneId ? terminalPaneId : "" })
        return paneLoader.status === Loader.Ready
            ? "ready" : ("loader-status=" + paneLoader.status)
    }

    function paneItem() { return paneLoader.item }
    function paneController() { return paneLoader.item ? paneLoader.item.controller : null }
    function paneLoaded() { return paneLoader.item ? paneLoader.item.pageLoaded : false }
    function paneStatusText() { return paneLoader.item ? paneLoader.item.statusText : "" }
    function paneAttach() {
        if (!paneLoader.item)
            return false
        paneLoader.item.attachNow()
        return paneLoader.item.attached
    }
    function paneKill() { if (paneLoader.item) paneLoader.item.killSession() }

    // The pane's WebEngineView, found structurally: TerminalPaneView keeps it
    // inside a Loader with no objectName, and a test has no business editing it.
    function findView(item) {
        if (!item)
            return null
        if (typeof item.runJavaScript === "function")
            return item
        if (item.item) {
            var nested = findView(item.item)
            if (nested)
                return nested
        }
        for (var i = 0; i < item.children.length; ++i) {
            var found = findView(item.children[i])
            if (found)
                return found
        }
        return null
    }

    // Keyboard focus for the page, so a key sent to the WINDOW is delivered to
    // the terminal rather than dropped. A user gets this by clicking in the
    // pane; a test that only wants to press a key should not have to.
    function focusPane() {
        var view = findView(paneLoader.item)
        if (!view)
            return false
        view.forceActiveFocus()
        return view.activeFocus
    }

    function evalJs(script) {
        win.jsFinished = false
        win.jsResult = ""
        var view = findView(paneLoader.item)
        if (!view) {
            win.jsResult = "NO_VIEW"
            win.jsFinished = true
            return
        }
        view.runJavaScript(script, function(result) {
            win.jsResult = (result === undefined || result === null) ? "" : String(result)
            win.jsFinished = true
        })
    }
}
)QML";

// The page's own status strip: written synchronously by TerminalHost
// .setConnectionState(), so it is readable without waiting on a repaint.
constexpr auto kJsStatus = R"JS(
(function () {
    try {
        var el = document.querySelector(".ch-terminal-status");
        if (!el) return "NO_STATUS";
        return el.dataset.state + "|" + el.textContent;
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// xterm's rendered screen.
//
// Read out of the PAGE's own diagnostics hook, which reports xterm's buffer,
// not out of the DOM. The .xterm-rows element only carries glyphs while the DOM
// renderer is active, and the page loads the WebGL addon whenever the host can
// run it (src/web/terminal/src/index.ts) — which disposes the DOM renderer and
// removes that element. Scraping the DOM therefore reported an empty screen on
// exactly the hosts where rendering works best. The DOM scrape stays as the
// fallback for a page too old to expose the hook.
constexpr auto kJsScreenText = R"JS(
(function () {
    try {
        if (typeof window.codeharborTerminalDiagnostics === "function") {
            var text = window.codeharborTerminalDiagnostics().screenText;
            if (typeof text === "string" && text.length > 0)
                return text;
        }
        var rows = document.querySelector(".xterm-rows");
        if (!rows) return "NO_ROWS";
        return rows.textContent.replace(/\u00a0/g, " ");
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// A real keydown on xterm's input target. Enter is handled entirely inside
// xterm's keydown path (no composition, no keypress), so a synthetic event is
// enough to drive the frozen bridge.sendInput() contract.
constexpr auto kJsPressEnter = R"JS(
(function () {
    try {
        var textarea = document.querySelector(".xterm-helper-textarea");
        if (!textarea) return "NO_TEXTAREA";
        textarea.focus();
        var event = new KeyboardEvent("keydown", {
            key: "Enter", code: "Enter", keyCode: 13, which: 13,
            bubbles: true, cancelable: true
        });
        textarea.dispatchEvent(event);
        return "SENT";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// A real paste into xterm's input target: xterm reads the ClipboardEvent's
// DataTransfer and pushes the text through the same data path a typed line
// takes. This is how the live gate below "types" a whole command from the PAGE
// rather than from C++.
constexpr auto kJsPasteTemplate = R"JS(
(function () {
    try {
        var textarea = document.querySelector(".xterm-helper-textarea");
        if (!textarea) return "NO_TEXTAREA";
        textarea.focus();
        var data = new DataTransfer();
        data.setData("text/plain", %1);
        var event = new ClipboardEvent("paste", {
            clipboardData: data, bubbles: true, cancelable: true
        });
        textarea.dispatchEvent(event);
        return "PASTED";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Apply the two renderer preferences the way TerminalPaneView.qml applies them,
// then report the apparent cell size the page ended up with. The reply is
// "cellWidth|cellHeight|fontCssPixels|cols|rows", or a diagnostic string.
constexpr auto kJsMeasureTemplate = R"JS(
(function () {
    try {
        if (typeof window.codeharborSetTerminalPreferences !== "function")
            return "NO_PREFERENCES_HOOK";
        window.codeharborSetTerminalPreferences(%1, %2);
        var d = window.codeharborTerminalDiagnostics();
        if (!d.cellCssPixels) return "NO_CELL";
        return d.cellCssPixels.width.toFixed(3) + "|" + d.cellCssPixels.height.toFixed(3)
             + "|" + d.fontCssPixels + "|" + d.cols + "|" + d.rows;
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// A real right-button press on the terminal, at a point inside the grid.
//
// Dispatched on the innermost element under the pointer — xterm's own screen
// when it exists — rather than on the surface itself, because that is where a
// user's pointer actually lands and it is the only way the swallowing can be
// shown to work: the page's handlers sit on `.ch-terminal-surface` in the
// CAPTURE phase, so an event aimed at a descendant still passes through them
// on its way down, while xterm.js's own handlers further in only see what the
// capture phase let through.
//
// The three events are the ones a browser really produces for a right click,
// in the order it produces them.
constexpr auto kJsRightPress = R"JS(
(function () {
    try {
        var surface = document.querySelector(".ch-terminal-surface");
        if (!surface) return "NO_SURFACE";
        var target = surface.querySelector(".xterm-screen") || surface;
        var rect = target.getBoundingClientRect();
        var x = Math.round(rect.left + rect.width / 3);
        var y = Math.round(rect.top + rect.height / 3);
        function press(type, button, buttons) {
            target.dispatchEvent(new MouseEvent(type, {
                button: button, buttons: buttons, clientX: x, clientY: y,
                bubbles: true, cancelable: true
            }));
        }
        press("mousedown", 2, 2);
        press("contextmenu", 2, 2);
        press("mouseup", 2, 0);
        return "PRESSED";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Press the left button and then the right one on the same spot, with a spy
// listening on xterm.js's own root element in the CAPTURE phase, and report
// what got through.
//
// This is how "the right button never reaches the remote side" is shown without
// a remote side: the page swallows that button at the surface in the CAPTURE
// phase, one level ABOVE that root, so an event aimed at anything inside the
// terminal is stopped on its way down and never arrives. What the spy cannot
// see, xterm.js cannot see either — and what xterm.js never sees, it cannot
// report.
//
// The spy sits there rather than at the document because a press that DOES
// arrive is then consumed by xterm.js — a plain one starts the page's selection
// (SelectionService stops it), a handed-over one becomes a mouse report (the
// terminal cancels it) — so at the document the two buttons would look alike
// for entirely different reasons.
//
// The left button is the control, and it is a control that cannot lie: it is
// dispatched on the same element, from the same code, and the only difference
// is which button it claims to be.
//
// The reply is "buttonN=<reached xterm.js>,<was cancelled>" for each button.
constexpr auto kJsComparePresses = R"JS(
(function () {
    try {
        var surface = document.querySelector(".ch-terminal-surface");
        if (!surface) return "NO_SURFACE";
        var target = surface.querySelector(".xterm-screen") || surface;
        var rect = target.getBoundingClientRect();
        var x = Math.round(rect.left + rect.width / 3);
        var y = Math.round(rect.top + rect.height / 3);
        var root = surface.querySelector(".xterm") || surface;
        var seen = 0;
        var spy = function () { seen += 1; };
        root.addEventListener("mousedown", spy, true);
        var parts = [];
        try {
            [0, 2].forEach(function (button) {
                seen = 0;
                var down = new MouseEvent("mousedown", {
                    button: button, buttons: button === 2 ? 2 : 1,
                    clientX: x, clientY: y, bubbles: true, cancelable: true
                });
                var uncancelled = target.dispatchEvent(down);
                parts.push("button" + button + "=" + seen + "," + (uncancelled ? 0 : 1));
                target.dispatchEvent(new MouseEvent("mouseup", {
                    button: button, buttons: 0, clientX: x, clientY: y,
                    bubbles: true, cancelable: true
                }));
                if (button === 2) {
                    target.dispatchEvent(new MouseEvent("contextmenu", {
                        button: 2, buttons: 2, clientX: x, clientY: y,
                        bubbles: true, cancelable: true
                    }));
                }
            });
        } finally {
            root.removeEventListener("mousedown", spy, true);
        }
        return parts.join("|");
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Everything worth knowing about the menu in one delimited reply, read the same
// way the measurement probe above reads the cell size:
// "menu=|open=|items=|copyDisabled=|hint=|selection=|mouse=".
// `mouse` is xterm's mouse tracking mode, which is the precondition for every
// claim about where a drag goes: "none" means no program is asking for the
// mouse, and a drag case that ran in that state would prove nothing.
// `menu` is the DOM element, `open` is the page's own diagnostics; they must
// always agree, and a case that only asked one of them would miss a menu that
// was left on screen after being logically closed.
constexpr auto kJsMenuState = R"JS(
(function () {
    try {
        var menu = document.querySelector("div.ch-terminal-menu");
        var d = window.codeharborTerminalDiagnostics();
        var copy = document.querySelector('.ch-terminal-menu-item[data-action="copy"]');
        return "menu=" + (menu ? 1 : 0)
             + "|open=" + (d.menuOpen ? 1 : 0)
             + "|items=" + (menu ? menu.querySelectorAll("button.ch-terminal-menu-item").length : 0)
             + "|copyDisabled=" + (copy ? (copy.disabled ? 1 : 0) : -1)
             + "|hint=" + (menu && menu.querySelector("div.ch-terminal-menu-hint") ? 1 : 0)
             + "|selection=" + (d.hasSelection ? 1 : 0)
             + "|mouse=" + d.mouseTrackingMode;
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// A recorder for input the page receives from OUTSIDE itself. Every other probe
// here makes its own events, which proves what the page does with an event but
// says nothing about whether a real one ever arrives: between the user's mouse
// and this document sit the QML pane's full-size MouseArea and the
// WebEngineView. Installed once, read as often as wanted.
constexpr auto kJsInstallInputSpy = R"JS(
(function () {
    try {
        window.__chInput = [];
        window.__chInputDetails = [];
        if (!window.__chInputSpy) {
            window.__chInputSpy = function (event) {
                window.__chInput.push(event.type + ":" + event.button);
                window.__chInputDetails.push({
                    type: event.type, button: event.button, buttons: event.buttons,
                    shift: event.shiftKey, alt: event.altKey, trusted: event.isTrusted,
                    x: event.clientX, y: event.clientY, cancelled: event.defaultPrevented
                });
                // Where the page believes the pointer was. The window and the
                // page do not share a coordinate system — the pane's header and
                // borders sit between them — and this is what lets a caller
                // work out the offset from one real press.
                window.__chLastPoint = { x: event.clientX, y: event.clientY };
            };
            ["mousedown", "mouseup", "contextmenu"].forEach(function (type) {
                document.addEventListener(type, window.__chInputSpy, true);
            });
        }
        return "SPY";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

constexpr auto kJsReadInputSpy = R"JS(
(function () {
    try {
        return (window.__chInput || []).join(",");
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// The offset between the window's coordinates and the page's, and the middle of
// the menu's Paste item in the page's: "pointerX|pointerY|itemX|itemY". Used to
// click a menu item with REAL input, which is the only way to give the page the
// user activation a browser demands before it will touch the clipboard.
constexpr auto kJsPasteItemGeometry = R"JS(
(function () {
    try {
        var point = window.__chLastPoint;
        var item = document.querySelector('.ch-terminal-menu-item[data-action="paste"]');
        if (!point || !item) return "NO_GEOMETRY";
        var rect = item.getBoundingClientRect();
        return Math.round(point.x) + "|" + Math.round(point.y)
             + "|" + Math.round(rect.left + rect.width / 2)
             + "|" + Math.round(rect.top + rect.height / 2);
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Where the character grid is in the page's coordinates, together with the
// point the page saw for the last REAL press: "pointerX|pointerY|left|top|
// width|height".
//
// A press only becomes a mouse report if it lands INSIDE the grid. xterm.js
// clamps an out-of-range press when it is making a selection but refuses to
// report one (IMouseService::getMouseReportCoords answers nothing for a point
// outside the screen element), so a drag aimed at the pane rather than at the
// grid quietly does neither and a case built on it would be measuring the
// padding. The window's coordinates are not the page's — the pane's header and
// borders sit between them — so the offset is taken from a real press whose
// window position the caller knows.
constexpr auto kJsGridGeometry = R"JS(
(function () {
    try {
        var point = window.__chLastPoint;
        var screen = document.querySelector(".xterm-screen");
        if (!point || !screen) return "NO_GEOMETRY";
        var rect = screen.getBoundingClientRect();
        return Math.round(point.x) + "|" + Math.round(point.y)
             + "|" + Math.round(rect.left) + "|" + Math.round(rect.top)
             + "|" + Math.round(rect.width) + "|" + Math.round(rect.height);
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// What the PAGE saw of the last key press: "ctrl=|meta=|shift=|key=".
//
// Qt and the browser do not agree about modifier names on every platform —
// macOS swaps Control and Command somewhere between QTest and Chromium — and
// which way round it comes out is a property of the machine, not of this
// application. A test that hardcoded a guess would pass on one platform and
// fail on another for a reason that has nothing to do with the behaviour under
// test, so the mapping is measured with one harmless key press instead.
constexpr auto kJsInstallKeySpy = R"JS(
(function () {
    try {
        window.__chKey = null;
        if (!window.__chKeySpy) {
            window.__chKeySpy = function (event) {
                window.__chKey = {
                    ctrl: event.ctrlKey, meta: event.metaKey,
                    shift: event.shiftKey, key: event.key,
                };
            };
            document.addEventListener("keydown", window.__chKeySpy, true);
        }
        return "SPY";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

constexpr auto kJsReadKeySpy = R"JS(
(function () {
    try {
        var k = window.__chKey;
        if (!k) return "NO_KEY";
        return "ctrl=" + (k.ctrl ? 1 : 0) + "|meta=" + (k.meta ? 1 : 0)
             + "|shift=" + (k.shift ? 1 : 0) + "|key=" + k.key;
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// An ordinary left press and release inside the page, used to clear a selection
// left behind by an earlier case: with no program holding the mouse, xterm.js
// drops its selection on the next press, which is what a user's next click does.
constexpr auto kJsPlainLeftPress = R"JS(
(function () {
    try {
        var surface = document.querySelector(".ch-terminal-surface");
        if (!surface) return "NO_SURFACE";
        var target = surface.querySelector(".xterm-screen") || surface;
        var rect = target.getBoundingClientRect();
        ["mousedown", "mouseup"].forEach(function (type) {
            target.dispatchEvent(new MouseEvent(type, {
                button: 0, buttons: type === "mousedown" ? 1 : 0, detail: 1,
                clientX: Math.round(rect.left + 4), clientY: Math.round(rect.top + 4),
                bubbles: true, cancelable: true,
            }));
        });
        return "PRESSED";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// A pointer wandering across the terminal with no button held. This is the
// reported bug in one line: tmux's in-grid menu closed on the first of these.
constexpr auto kJsMovePointer = R"JS(
(function () {
    try {
        var surface = document.querySelector(".ch-terminal-surface");
        if (!surface) return "NO_SURFACE";
        var target = surface.querySelector(".xterm-screen") || surface;
        var rect = surface.getBoundingClientRect();
        for (var i = 1; i <= 8; ++i) {
            target.dispatchEvent(new MouseEvent("mousemove", {
                button: 0, buttons: 0,
                clientX: Math.round(rect.left + (rect.width * i) / 10),
                clientY: Math.round(rect.top + (rect.height * i) / 10),
                bubbles: true, cancelable: true
            }));
        }
        return "MOVED";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Escape, sent to whatever holds the keyboard — the menu focuses its first
// usable item when it opens, so that is the menu itself while it is up.
constexpr auto kJsPressEscape = R"JS(
(function () {
    try {
        var target = document.activeElement || document.querySelector(".ch-terminal-surface");
        if (!target) return "NO_TARGET";
        target.dispatchEvent(new KeyboardEvent("keydown", {
            key: "Escape", code: "Escape", keyCode: 27, which: 27,
            bubbles: true, cancelable: true
        }));
        return "SENT";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Choose the menu's Select All item, the way a user chooses it: a click on the
// button. That both closes the menu and gives the terminal a selection, which
// is what the Copy item's enabled state is supposed to follow.
constexpr auto kJsChooseSelectAll = R"JS(
(function () {
    try {
        var item = document.querySelector('.ch-terminal-menu-item[data-action="select-all"]');
        if (!item) return "NO_ITEM";
        item.click();
        return "CHOSEN";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// Choose the menu's Paste item. Unlike the others this one finishes
// asynchronously: the page has to ask the browser for the clipboard's contents
// before it can hand them to the terminal, so the caller waits for the result
// at the far end rather than for this reply.
constexpr auto kJsChoosePaste = R"JS(
(function () {
    try {
        var item = document.querySelector('.ch-terminal-menu-item[data-action="paste"]');
        if (!item) return "NO_ITEM";
        if (item.disabled) return "DISABLED";
        item.click();
        return "CHOSEN";
    } catch (e) { return "ERR:" + e; }
})()
)JS";

// The real stylesheet gives FitAddon a fixed flex surface. An unstyled,
// content-sized iframe creates a ResizeObserver feedback loop absent from the
// shipped page. Capture errors without suppressing browser reporting.
constexpr auto kJsIsolatedTerminalCase = R"JS(
(function (run, resultKey) {
    var frame = document.createElement("iframe");
    frame.style.cssText = "position:fixed;width:640px;height:480px;left:0;top:0;border:0";
    document.body.appendChild(frame);
    var doc = frame.contentDocument;
    var view = frame.contentWindow;
    var root = doc.createElement("div");
    root.id = "ch-terminal-root";
    doc.body.appendChild(root);
    var errors = [];
    var host = null;
    var finished = false;
    window[resultKey] = { done: false, status: "STYLES", errors: errors };
    function record(reason) {
        errors.push(reason && typeof reason.stack === "string" ? reason.stack : String(reason));
    }
    function onError(event) { record(event.error || event.message); }
    function onRejection(event) { record(event.reason); }
    window.addEventListener("error", onError);
    view.addEventListener("error", onError);
    window.addEventListener("unhandledrejection", onRejection);
    view.addEventListener("unhandledrejection", onRejection);
    function dispose() {
        if (!host) return;
        var outgoing = host;
        host = null;
        try { outgoing.dispose(); } catch (error) { record(error); }
    }
    function finish(status) {
        if (finished) return;
        finished = true;
        dispose();
        frame.remove();
        window.removeEventListener("error", onError);
        view.removeEventListener("error", onError);
        window.removeEventListener("unhandledrejection", onRejection);
        view.removeEventListener("unhandledrejection", onRejection);
        window[resultKey] = { done: true, status: status, errors: errors };
    }
    var styles = [];
    for (var source of document.querySelectorAll('style, link[rel="stylesheet"]')) {
        var clone = source.cloneNode(true);
        if (source.tagName === "LINK") {
            clone.href = source.href;
            styles.push(new Promise(function (resolve, reject) {
                clone.onload = resolve;
                clone.onerror = function () { reject(new Error("fixture stylesheet failed")); };
            }));
        }
        doc.head.appendChild(clone);
    }
    Promise.all(styles).then(function () {
        var key = "codeharbor.terminal.disableWebgl";
        var previous = sessionStorage.getItem(key);
        try {
            sessionStorage.setItem(key, "1");
            run({
                root: root, doc: doc, view: view,
                mount: function (bridge) {
                    host = CodeHarborTerminal.mountTerminal(root, bridge);
                    return host;
                },
                dispose: dispose,
                finish: finish,
                afterMount: function (action) {
                    // xterm 5's Viewport constructor queues an unowned zero-
                    // delay startup sync. Let that earlier task run while its
                    // renderer exists, then dispose before the 120ms recovery
                    // timer. This is startup ordering, not a retry or sleep.
                    setTimeout(function () {
                        try { action(); } catch (error) {
                            record(error);
                            finish("CASE_THROW");
                        }
                    }, 0);
                }
            });
        } catch (error) {
            record(error);
            finish("MOUNT_THROW");
        } finally {
            if (previous === null) sessionStorage.removeItem(key);
            else sessionStorage.setItem(key, previous);
        }
    }, function (error) {
        record(error);
        finish("STYLESHEET_THROW");
    });
    return "STARTED";
})
)JS";

} // namespace

class TstTerminalPage : public QObject {
    Q_OBJECT

public slots:
    void captureTerminalLink(const QUrl& url) { m_openedLinks.append(url); }

private slots:
    void initTestCase();
    void cleanupTestCase();

    void rendererReportsItsInitialSizeToTheController();
    void controllerStateAndOutputReachTheRenderer();
    void keystrokesReachTheControllerTransport();
    void altVerticalArrowsReachTheControllerTransport();
    // The two renderer preferences must not be multiplied together: raising the
    // pixel ratio buys sharpness, and only the font size decides how big the
    // text looks.
    void apparentTextSizeIgnoresThePixelRatio();
    void disposingARecoveredRendererCancelsItsDelayedPtyResize();
    void aClipboardReadCannotPasteIntoAReplacementPty();
    // The right mouse button belongs to the application, not to the remote
    // side: it opens the page's own menu, that menu stays put while the pointer
    // moves, Escape closes it, and nothing about the press ever reaches the
    // terminal's transport.
    void rightClickOpensTheApplicationMenu();
    void theMenuOutlivesPointerMovement();
    void escapeClosesTheMenu();
    void rightClickSendsNothingToTheRemoteSide();
    void copyIsOfferedOnlyWhenThereIsSomethingToCopy();
    // Paste is the one menu command that leaves the page: it reads the system
    // clipboard through the browser and hands the text to the terminal, which
    // sends it to the remote side. Every step of that is a place it can fail
    // silently, so it is checked at the far end.
    void pasteFromTheMenuReachesTheRemoteSide();
    // The copy shortcut, and the key it is deliberately NOT: Ctrl+C is the
    // interrupt every shell user relies on, so copying is Ctrl+Shift+C (Cmd+C
    // on macOS). Both halves are checked, because getting either wrong is a
    // daily annoyance.
    void copyShortcutReachesTheSystemClipboard();
    // Everything above drives the page with events the page makes for itself.
    // This one uses REAL Qt input, delivered to the window and through the QML
    // pane, because that path has an input-sniffing MouseArea over the whole
    // pane and a WebEngineView with a context menu of its own.
    void realMouseInputTravelsThroughTheQmlPane();
    void oscWebLinksOpenOnlyOnModifiedClick();
    // The same promise under the OTHER mouse encoding. With ?1000h alone
    // xterm.js stays on its default X10 encoding, whose reports are BINARY data
    // rather than text and used to be dropped by the page outright.
    void x10MouseReportsReachTheRemoteSideAsBytes();
    // Declared last: it takes the pane live and leaves it attached to a real
    // remote shell.
    void livePaneRendersARealRemoteShell();

private:
    QString evalJs(const QString& script, int timeoutMs = kProbeTimeoutMs);
    bool waitForJs(const QString& script, const QString& needle, int timeoutMs);
    bool waitForRendererInputTransport();
    // Paste `line` into the terminal from the page, repeating until `needle`
    // shows up on xterm's screen. The retype matters: the first keystrokes can
    // land before the shell inside a freshly created tmux session has readline.
    bool pasteUntilScreenContains(const QString& line, const QString& needle, int timeoutMs);
    // Open the page's menu with a real right-button press and return the
    // delimited state reply, having first insisted the menu is up.
    QString openTerminalMenu();
    // Escape, then wait for the menu to be gone. Every case that opens the menu
    // ends with this, so the next one starts from a closed menu.
    void closeTerminalMenu();

    ch::CodeharbordClient m_client;
    QTemporaryDir m_profileDirectory;
    ch::ViewerProfiles m_profiles{&m_client, privateProfileRoot(m_profileDirectory)};
    ch::ViewerModel m_viewers{&m_client};
    // Disconnected for the renderer tests, so attach() refuses and the pane
    // shows its "not connected" chrome — exactly what a user sees before a
    // server is configured. The live test connects it for real.
    ch::SshConnectionPool m_pool;
    TerminalFactory m_factory{&m_pool};

    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_window;
    TerminalController* m_controller = nullptr;
    QList<QUrl> m_openedLinks;
};

void TstTerminalPage::initTestCase()
{
    m_viewers.setProfiles(&m_profiles);

    m_engine = std::make_unique<QQmlEngine>();
    m_engine->rootContext()->setContextProperty(QStringLiteral("viewers"), &m_viewers);
    m_engine->rootContext()->setContextProperty(QStringLiteral("terminalFactory"), &m_factory);

    QQmlComponent component(m_engine.get());
    component.setData(QByteArray(kShellQml), QUrl(QStringLiteral("qrc:/tst_terminalpage/shell.qml")));
    QVERIFY2(!component.isError(), qPrintable(component.errorString()));
    m_window.reset(component.create());
    QVERIFY2(m_window != nullptr, qPrintable(component.errorString()));

    QVariant opened;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "openPane", Q_RETURN_ARG(QVariant, opened),
                                      Q_ARG(QVariant, QStringLiteral("dev-page")),
                                      Q_ARG(QVariant, QStringLiteral("term-page")),
                                      Q_ARG(QVariant, QStringLiteral("/tmp")),
                                      // No row id: these three cases are about the
                                      // renderer and the bridge, and the pool is
                                      // deliberately disconnected, so the pane never
                                      // gets as far as needing an identity.
                                      Q_ARG(QVariant, QString())));
    QCOMPARE(opened.toString(), QStringLiteral("ready"));

    QVariant controller;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "paneController",
                                      Q_RETURN_ARG(QVariant, controller)));
    m_controller = controller.value<TerminalController*>();
    QVERIFY2(m_controller != nullptr, "the pane did not mint a controller through terminalFactory");

    // Wait for Chromium to load the packaged page. A box that cannot host
    // WebEngine skips rather than fails; that is a machine property.
    QElapsedTimer clock;
    clock.start();
    QVariant loaded;
    while (clock.elapsed() < kPageLoadTimeoutMs) {
        QVERIFY(QMetaObject::invokeMethod(m_window.get(), "paneLoaded",
                                          Q_RETURN_ARG(QVariant, loaded)));
        if (loaded.toBool())
            break;
        QTest::qWait(100);
    }
    if (!loaded.toBool()) {
        QVariant status;
        QMetaObject::invokeMethod(m_window.get(), "paneStatusText", Q_RETURN_ARG(QVariant, status));
        QSKIP(qPrintable(QStringLiteral("the terminal page never loaded in %1 ms (%2); "
                                        "WebEngine cannot run under this recipe")
                             .arg(kPageLoadTimeoutMs)
                             .arg(status.toString())));
    }
    qInfo("terminal page loaded in %lld ms", clock.elapsed());
}

void TstTerminalPage::cleanupTestCase()
{
    m_window.reset();
    m_engine.reset();
}

QString TstTerminalPage::evalJs(const QString& script, int timeoutMs)
{
    if (!QMetaObject::invokeMethod(m_window.get(), "evalJs", Q_ARG(QVariant, script)))
        return QStringLiteral("INVOKE_FAILED");
    QElapsedTimer clock;
    clock.start();
    while (!m_window->property("jsFinished").toBool() && clock.elapsed() < timeoutMs)
        QTest::qWait(50);
    return m_window->property("jsFinished").toBool() ? m_window->property("jsResult").toString()
                                                     : QStringLiteral("JS_TIMEOUT");
}

bool TstTerminalPage::waitForJs(const QString& script, const QString& needle, int timeoutMs)
{
    QElapsedTimer clock;
    clock.start();
    QString last;
    while (clock.elapsed() < timeoutMs) {
        last = evalJs(script, timeoutMs);
        if (last.contains(needle))
            return true;
        QTest::qWait(100);
    }
    qWarning().noquote() << "probe never matched" << needle << "last:" << last.left(400);
    return false;
}

bool TstTerminalPage::waitForRendererInputTransport()
{
    if (!m_controller || !m_controller->parent())
        return false;
    const auto* bridge = m_controller->parent()->findChild<ch::TerminalBridge*>(
        QString(), Qt::FindDirectChildrenOnly);
    if (!bridge)
        return false;
    const quint64 expected = bridge->inputGeneration();
    const QString probe = QStringLiteral(
        "(function () { var state = window.codeharborTerminalDiagnostics"
        " && window.codeharborTerminalDiagnostics();"
        " return state && state.inputGeneration === %1 ? 'CURRENT' : JSON.stringify(state); })()")
                              .arg(expected);
    return waitForJs(probe, QStringLiteral("CURRENT"), kProbeTimeoutMs);
}

// (1) The size handshake. xterm measures its own cells, so the renderer is the
// only thing that knows the pane's real cols x rows; if that never crosses the
// bridge the remote PTY is stuck at whatever the channel defaulted to.
void TstTerminalPage::rendererReportsItsInitialSizeToTheController()
{
    QTRY_VERIFY_WITH_TIMEOUT(m_controller->columns() > 0 && m_controller->rows() > 0,
                             kProbeTimeoutMs);
    qInfo("renderer reported %d x %d", m_controller->columns(), m_controller->rows());

    // A pane this size fits well more than the 1x1 a broken fit() would report.
    QVERIFY(m_controller->columns() >= 20);
    QVERIFY(m_controller->rows() >= 5);
}

void TstTerminalPage::disposingARecoveredRendererCancelsItsDelayedPtyResize()
{
    const QString script = QString::fromLatin1(kJsIsolatedTerminalCase)
        + QStringLiteral("(") + QString::fromUtf8(R"JS(
function (fixture) {
    var sizes = [];
    fixture.mount({
        inputGeneration: 1,
        sendInput: function (text, generation, done) { done(true); },
        sendBinaryInput: function (text, generation, done) { done(true); },
        resize: function (cols, rows) { sizes.push([cols, rows]); },
        notifyViewVisible: function () {},
        notifyOutputConsumed: function () {}
    });
    var recoveryScheduled = sizes.length >= 2
        && sizes[sizes.length - 1][0] !== sizes[0][0];
    fixture.afterMount(function () {
        fixture.dispose();
        var countAtDisposal = sizes.length;
        setTimeout(function () {
            fixture.finish(recoveryScheduled && sizes.length === countAtDisposal
                ? "NO_LATE_RESIZE" : "LATE_OR_MISSING_RECOVERY:" + JSON.stringify(sizes));
        }, 200);
    });
}
)JS") + QStringLiteral(", '__chDisposedRecovery')");
    QCOMPARE(evalJs(script), QStringLiteral("STARTED"));
    const QString probe = QStringLiteral("JSON.stringify(window.__chDisposedRecovery)");
    QVERIFY2(waitForJs(probe, QStringLiteral("\"done\":true"), kProbeTimeoutMs),
             qPrintable(evalJs(probe)));
    const QJsonObject result = QJsonDocument::fromJson(evalJs(probe).toUtf8()).object();
    QVERIFY2(result.value(QStringLiteral("errors")).toArray().isEmpty(),
             qPrintable(QString::fromUtf8(
                 QJsonDocument(result.value(QStringLiteral("errors")).toArray())
                     .toJson(QJsonDocument::Compact))));
    QCOMPARE(result.value(QStringLiteral("status")).toString(), QStringLiteral("NO_LATE_RESIZE"));
}

void TstTerminalPage::aClipboardReadCannotPasteIntoAReplacementPty()
{
    const QString script = QString::fromLatin1(kJsIsolatedTerminalCase)
        + QStringLiteral("(") + QString::fromUtf8(R"JS(
function (fixture) {
    fixture.doc.execCommand = function () { return false; };
    var finishClipboard;
    Object.defineProperty(fixture.view.navigator, "clipboard", {
        configurable: true,
        value: {
            readText: function () {
                return new Promise(function (resolve) { finishClipboard = resolve; });
            }
        }
    });
    var sent = [];
    var host = fixture.mount({
        inputGeneration: 1,
        sendInput: function (text, generation, done) { sent.push(text); done(true); },
        sendBinaryInput: function (text, generation, done) { sent.push(text); done(true); },
        resize: function () {},
        notifyViewVisible: function () {},
        notifyOutputConsumed: function () {}
    });
    fixture.afterMount(function () {
        fixture.root.querySelector(".ch-terminal-surface").dispatchEvent(new MouseEvent("contextmenu", {
            button: 2, bubbles: true, cancelable: true
        }));
        var paste = fixture.root.querySelector('[data-action="paste"]');
        if (!paste) { fixture.finish("NO_MENU"); return; }
        paste.click();
        if (!finishClipboard) { fixture.finish("NO_CLIPBOARD_READ"); return; }
        host.setInputGeneration(2);
        finishClipboard("text requested for the preceding PTY");
        setTimeout(function () {
            fixture.finish(sent.length === 0 ? "NO_STALE_PASTE" : "PASTED:" + sent);
        }, 50);
    });
}
)JS") + QStringLiteral(", '__chStaleClipboard')");
    QCOMPARE(evalJs(script), QStringLiteral("STARTED"));
    const QString probe = QStringLiteral("JSON.stringify(window.__chStaleClipboard)");
    QVERIFY2(waitForJs(probe, QStringLiteral("\"done\":true"), kProbeTimeoutMs),
             qPrintable(evalJs(probe)));
    const QJsonObject result = QJsonDocument::fromJson(evalJs(probe).toUtf8()).object();
    QVERIFY2(result.value(QStringLiteral("errors")).toArray().isEmpty(),
             qPrintable(QString::fromUtf8(
                 QJsonDocument(result.value(QStringLiteral("errors")).toArray())
                     .toJson(QJsonDocument::Compact))));
    QCOMPARE(result.value(QStringLiteral("status")).toString(), QStringLiteral("NO_STALE_PASTE"));
}

// (2) C++ -> JS across the real channel: the lifecycle string lands in the
// page's status strip, and output lands in xterm's screen.
void TstTerminalPage::controllerStateAndOutputReachTheRenderer()
{
    m_controller->setState(TerminalState::Ready);
    QVERIFY2(waitForJs(QString::fromLatin1(kJsStatus), ch::toString(TerminalState::Ready),
                       kProbeTimeoutMs),
             "the page never showed the Ready state");

    m_controller->ingestOutput(QByteArrayLiteral("CH_PAGE_MARKER_alpha\r\n"));
    QVERIFY2(waitForJs(QString::fromLatin1(kJsScreenText), QStringLiteral("CH_PAGE_MARKER_alpha"),
                       kProbeTimeoutMs),
             "controller output never reached the xterm.js screen");
    qInfo("output crossed the bridge into the renderer");

    // A drop must be visible rather than silent.
    m_controller->setState(TerminalState::Disconnected);
    QVERIFY2(waitForJs(QString::fromLatin1(kJsStatus), ch::toString(TerminalState::Disconnected),
                       kProbeTimeoutMs),
             "the page never showed the Disconnected state");
    m_controller->setState(TerminalState::Ready);
}

// (3) JS -> C++: a keystroke in the terminal must reach the transport the
// controller writes to — the frozen bridge.sendInput() contract, end to end.
void TstTerminalPage::keystrokesReachTheControllerTransport()
{
    // WriteOnly, not ReadWrite: a QBuffer hands back everything written into it
    // as READABLE data, so a ReadWrite buffer would feed the keystroke straight
    // back to the controller as terminal OUTPUT and echo it onto the real xterm
    // screen the next test inspects. The controller refuses to read a transport
    // that is not readable, so write-only keeps the direction one-way.
    QBuffer transport;
    QVERIFY(transport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&transport);
    QVERIFY(waitForRendererInputTransport());

    QCOMPARE(evalJs(QString::fromLatin1(kJsPressEnter)), QStringLiteral("SENT"));
    QTRY_VERIFY_WITH_TIMEOUT(transport.data().contains('\r'), kProbeTimeoutMs);
    qInfo() << "keystroke reached the transport as" << transport.data().toHex();

    m_controller->setTransport(nullptr);
}

void TstTerminalPage::altVerticalArrowsReachTheControllerTransport()
{
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY(window);
    if (!QTest::qWaitForWindowExposed(window))
        QSKIP("the window was never exposed, so real input cannot be delivered");
    QVariant focused;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "focusPane",
                                      Q_RETURN_ARG(QVariant, focused)));
    QVERIFY(focused.toBool());

    QBuffer transport;
    QVERIFY(transport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&transport);
    QVERIFY(waitForRendererInputTransport());

    QVERIFY(waitForJs(QStringLiteral(
        "window.codeharborFocusTerminal();"
        "window.codeharborTerminalDiagnostics().inputFocused ? 'FOCUSED' : 'WAIT'"),
        QStringLiteral("FOCUSED"), kProbeTimeoutMs));
    QTest::keyClick(window, Qt::Key_Up, Qt::AltModifier);
    QTest::keyClick(window, Qt::Key_Down, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(transport.data(), QByteArrayLiteral("\x1b[1;3A\x1b[1;3B"), 5000);

    m_controller->setTransport(nullptr);
}

// (4) The two renderer preferences are independent. The pixel ratio decides how
// many physical pixels back one logical pixel — it buys sharpness — while the
// font size alone decides how big the text looks. Multiplying them, as the page
// once effectively did, means a user who wants nine-point text at one-and-a-half
// times the resolution has to ask for six points and guess at the arithmetic.
void TstTerminalPage::apparentTextSizeIgnoresThePixelRatio()
{
    struct Measurement {
        double cellWidth = 0.0;
        double cellHeight = 0.0;
        double fontCssPixels = 0.0;
        int cols = 0;
        int rows = 0;
    };
    const auto measure = [this](int points, double ratio) {
        const QString reply = evalJs(QString::fromLatin1(kJsMeasureTemplate)
                                         .arg(points)
                                         .arg(ratio));
        const QStringList parts = reply.split(QLatin1Char('|'));
        Measurement measurement;
        if (parts.size() != 5) {
            qWarning().noquote() << "measurement probe replied" << reply;
            return measurement;
        }
        measurement.cellWidth = parts.at(0).toDouble();
        measurement.cellHeight = parts.at(1).toDouble();
        measurement.fontCssPixels = parts.at(2).toDouble();
        measurement.cols = parts.at(3).toInt();
        measurement.rows = parts.at(4).toInt();
        return measurement;
    };

    const Measurement plain = measure(9, 1.0);
    QVERIFY2(plain.cellWidth > 0.0 && plain.cellHeight > 0.0,
             "the page reported no cell size at all");

    // The user's exact complaint: nine points at one-and-a-half times the
    // resolution must look like nine points, not like thirteen and a half.
    for (const double ratio : {1.5, 2.0, 4.0}) {
        const Measurement scaled = measure(9, ratio);
        // A tolerance of half a CSS pixel, because the renderer rounds its cell
        // to whole device pixels and a fractional ratio can move that rounding
        // by a fraction of a logical pixel. A ratio being multiplied into the
        // font size would move it by tens of per cent, never by this much.
        QVERIFY2(std::abs(scaled.cellWidth - plain.cellWidth) <= 0.5
                     && std::abs(scaled.cellHeight - plain.cellHeight) <= 0.5,
                 qPrintable(QStringLiteral("pixel ratio %1 changed the apparent text size: "
                                           "%2x%3 CSS pixels per cell against %4x%5 at ratio 1")
                                .arg(ratio)
                                .arg(scaled.cellWidth)
                                .arg(scaled.cellHeight)
                                .arg(plain.cellWidth)
                                .arg(plain.cellHeight)));
        QCOMPARE(scaled.fontCssPixels, plain.fontCssPixels);
    }

    // ...and the font size still does what it says, at a raised ratio.
    // Not `small`/`large`: Windows' rpcndr.h defines `small` as a macro for
    // `char`, so a variable of that name stops the file compiling on MSVC.
    const Measurement smaller = measure(6, 1.5);
    const Measurement larger = measure(12, 1.5);
    QVERIFY2(smaller.cellHeight < plain.cellHeight && larger.cellHeight > plain.cellHeight,
             qPrintable(QStringLiteral("the font size stopped changing the text size at ratio "
                                       "1.5: 6pt gave %1, 9pt gave %2, 12pt gave %3")
                            .arg(smaller.cellHeight)
                            .arg(plain.cellHeight)
                            .arg(larger.cellHeight)));
    // A smaller cell must also mean more of them, or the grid the remote shell
    // is told about has stopped following what is on screen.
    QVERIFY2(smaller.rows > larger.rows && smaller.cols > larger.cols,
             "the grid did not follow the cell size");

    measure(13, 0.0);
}

QString TstTerminalPage::openTerminalMenu()
{
    if (evalJs(QString::fromLatin1(kJsRightPress)) != QStringLiteral("PRESSED"))
        return QStringLiteral("PRESS_FAILED");
    // The menu is built synchronously inside the contextmenu handler, but the
    // reply above and the reply below are two separate trips into the renderer,
    // so the state is polled rather than read once.
    QString state;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < kProbeTimeoutMs) {
        state = evalJs(QString::fromLatin1(kJsMenuState));
        if (state.startsWith(QStringLiteral("menu=1")))
            return state;
        QTest::qWait(50);
    }
    return state;
}

void TstTerminalPage::closeTerminalMenu()
{
    evalJs(QString::fromLatin1(kJsPressEscape));
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < kProbeTimeoutMs) {
        if (evalJs(QString::fromLatin1(kJsMenuState)).startsWith(QStringLiteral("menu=0")))
            return;
        QTest::qWait(50);
    }
}

// (5) The right button opens the APPLICATION's menu.
//
// The pane's tmux session runs with mouse reporting on, so tmux used to get the
// right button and answer it with a menu drawn inside the terminal grid. That
// menu could not be used with a mouse (see the next case), and tmux's binding
// for it is global, so the fix is to keep the button out of the remote side
// altogether and put a real menu of the page's own in its place.
void TstTerminalPage::rightClickOpensTheApplicationMenu()
{
    const QString state = openTerminalMenu();
    QVERIFY2(state.startsWith(QStringLiteral("menu=1")),
             qPrintable(QStringLiteral("a right-button press did not put a "
                                       "div.ch-terminal-menu on the page: %1")
                            .arg(state)));
    // The page's own diagnostics must agree with the DOM: a menu that is on
    // screen while the page believes it is closed answers to nothing.
    QVERIFY2(state.contains(QStringLiteral("|open=1")),
             qPrintable(QStringLiteral("the page does not report its menu as open: %1")
                            .arg(state)));
    // Copy, Paste and Select All, plus the line naming the modifier that draws
    // a local selection — without it the menu is the only discoverable place
    // that behaviour is written down.
    QVERIFY2(state.contains(QStringLiteral("|items=3")),
             qPrintable(QStringLiteral("the menu did not offer three items: %1").arg(state)));
    QVERIFY2(state.contains(QStringLiteral("|hint=1")),
             qPrintable(QStringLiteral("the menu lost its selection hint: %1").arg(state)));

    closeTerminalMenu();
}

// (6) The bug as it was reported: the menu vanished as soon as the mouse
// moved. tmux redraws its in-grid menu away on the next mouse report, and a
// moving pointer produces one per motion. The replacement is ordinary DOM, so
// motion over the terminal must leave it exactly where it is.
void TstTerminalPage::theMenuOutlivesPointerMovement()
{
    QVERIFY2(openTerminalMenu().startsWith(QStringLiteral("menu=1")),
             "the menu did not open, so its survival cannot be judged");

    QCOMPARE(evalJs(QString::fromLatin1(kJsMovePointer)), QStringLiteral("MOVED"));
    QTest::qWait(250);

    const QString state = evalJs(QString::fromLatin1(kJsMenuState));
    QVERIFY2(state.startsWith(QStringLiteral("menu=1")) && state.contains(QStringLiteral("|open=1")),
             qPrintable(QStringLiteral("moving the pointer over the terminal closed the menu: %1")
                            .arg(state)));

    closeTerminalMenu();
}

// (7) Escape closes it, because a menu the keyboard cannot dismiss is a trap.
// Both the element and the page's own view of the menu must go.
void TstTerminalPage::escapeClosesTheMenu()
{
    QVERIFY2(openTerminalMenu().startsWith(QStringLiteral("menu=1")),
             "the menu did not open, so closing it cannot be judged");

    QCOMPARE(evalJs(QString::fromLatin1(kJsPressEscape)), QStringLiteral("SENT"));

    QString state;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < kProbeTimeoutMs) {
        state = evalJs(QString::fromLatin1(kJsMenuState));
        if (state.startsWith(QStringLiteral("menu=0")))
            break;
        QTest::qWait(50);
    }
    QVERIFY2(state.startsWith(QStringLiteral("menu=0")),
             qPrintable(QStringLiteral("Escape left the menu element on the page: %1").arg(state)));
    QVERIFY2(state.contains(QStringLiteral("|open=0")),
             qPrintable(QStringLiteral("Escape removed the menu but the page still "
                                       "believes it is open: %1")
                            .arg(state)));
}

// (8) A right click produces no terminal input at all.
//
// Two things have to hold, and one without the other proves little. The page
// must write nothing to the controller's transport, which is read here exactly
// the way the keystroke case above reads it — a QBuffer standing in for the
// remote end. And the press must not get as far as xterm.js in the first place,
// because a terminal only reports mouse events while the program on the far end
// has asked for them, so silence alone could just mean nobody was asking.
//
// The second half is checked in the page: the press is swallowed at the surface
// in the capture phase, one level above xterm.js's own root element, so it
// never reaches the element every one of xterm.js's listeners is attached to.
// A left press dispatched by the same code on the same spot is the control, and
// it must arrive there.
//
// Mouse reporting is switched on for the duration with the DECSET sequence a
// remote program (tmux, here) sends when it wants the mouse, so the terminal is
// in the state where a forwarded button WOULD be reported.
void TstTerminalPage::rightClickSendsNothingToTheRemoteSide()
{
    // WriteOnly for the same reason as the keystroke case above: a readable
    // QBuffer would feed everything written into it back to the controller as
    // terminal output.
    QBuffer transport;
    QVERIFY(transport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&transport);
    QVERIFY(waitForRendererInputTransport());

    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000h"));
    QVERIFY2(waitForJs(QString::fromLatin1(kJsMenuState), QStringLiteral("|mouse=vt200"),
                       kProbeTimeoutMs),
             "mouse reporting never became active, so no remote report could be expected");

    const QString reply = evalJs(QString::fromLatin1(kJsComparePresses));
    qInfo().noquote() << "presses seen at the document (reached,cancelled):" << reply;
    const QStringList parts = reply.split(QLatin1Char('|'));
    QVERIFY2(parts.size() == 2, qPrintable(QStringLiteral("the press probe replied %1").arg(reply)));
    // The control: an ordinary left press travels the whole way, so the probe
    // itself works and the terminal really is being clicked on.
    QVERIFY2(!parts.at(0).startsWith(QStringLiteral("button0=0,")),
             qPrintable(QStringLiteral("the left button did not reach the terminal either, so "
                                       "this case proves nothing: %1")
                            .arg(reply)));
    // The claim: the right press is stopped and cancelled at the surface, so
    // nothing inside — xterm.js included — ever sees it.
    QCOMPARE(parts.at(1), QStringLiteral("button2=0,1"));

    // ...and, the whole point of stopping it there, nothing was sent to the
    // remote side. Nothing to wait FOR, so the wait is for the absence: long
    // enough that a report crossing the bridge would have arrived.
    QTest::qWait(1000);
    QVERIFY2(transport.data().isEmpty(),
             qPrintable(QStringLiteral("a right click sent %1 to the remote side")
                            .arg(QString::fromLatin1(transport.data().toHex()))));

    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000l"));
    m_controller->setTransport(nullptr);
    // The probe's right press opened the menu; leave the page closed.
    closeTerminalMenu();
}

// (9) Copy is offered only when there is something to copy.
//
// A Copy item that is always live is worse than none: it silently does nothing,
// and the user cannot tell whether the selection they made was taken. The state
// is read from the menu the page actually built, and the selection is made the
// way a user makes one here — by choosing Select All from the menu itself.
void TstTerminalPage::copyIsOfferedOnlyWhenThereIsSomethingToCopy()
{
    const QString empty = openTerminalMenu();
    QVERIFY2(empty.contains(QStringLiteral("|selection=0")),
             qPrintable(QStringLiteral("the terminal already held a selection, so a "
                                       "disabled Copy would prove nothing: %1")
                            .arg(empty)));
    QVERIFY2(empty.contains(QStringLiteral("|copyDisabled=1")),
             qPrintable(QStringLiteral("Copy was offered with nothing selected: %1").arg(empty)));

    // Choosing Select All closes the menu and leaves a selection behind.
    QCOMPARE(evalJs(QString::fromLatin1(kJsChooseSelectAll)), QStringLiteral("CHOSEN"));
    QTest::qWait(250);

    const QString selected = openTerminalMenu();
    QVERIFY2(selected.contains(QStringLiteral("|selection=1")),
             qPrintable(QStringLiteral("Select All left the terminal with no selection: %1")
                            .arg(selected)));
    QVERIFY2(selected.contains(QStringLiteral("|copyDisabled=0")),
             qPrintable(QStringLiteral("Copy stayed disabled with the whole screen "
                                       "selected: %1")
                            .arg(selected)));

    closeTerminalMenu();
}

// (10) Paste, from the menu, all the way to the remote side.
//
// This is the only menu command whose work happens outside the page: the item's
// handler asks the browser for the system clipboard, which is an asynchronous
// request that Chromium refuses unless the view allows JavaScript both to reach
// the clipboard and to paste (both are set in TerminalPaneView.qml). If any of
// that is wrong the failure is silent — the menu closes, and nothing is pasted.
// So the clipboard is filled here, the item is chosen the way a user chooses it,
// and the marker is looked for at the far end of the pane's transport: the same
// place a keystroke arrives, which means it travelled the page's terminal, its
// input pacing and the WebChannel bridge to get there.
void TstTerminalPage::pasteFromTheMenuReachesTheRemoteSide()
{
    QClipboard* clipboard = QGuiApplication::clipboard();
    QVERIFY2(clipboard != nullptr, "this platform has no clipboard, so paste cannot be tested");
    // Distinctive, and free of anything a terminal would treat as a control
    // sequence, so finding it in the transport means the whole string arrived.
    const QString marker = QStringLiteral("codeharbor-menu-paste-marker-4711");
    clipboard->setText(marker);
    QCOMPARE(clipboard->text(), marker);

    // WriteOnly for the same reason as the keystroke case: a readable QBuffer
    // would feed everything written into it back to the controller as output.
    QBuffer transport;
    QVERIFY(transport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&transport);
    QVERIFY(waitForRendererInputTransport());

    const QString state = openTerminalMenu();
    QVERIFY2(state.startsWith(QStringLiteral("menu=1")),
             qPrintable(QStringLiteral("the menu did not open: %1").arg(state)));
    QCOMPARE(evalJs(QString::fromLatin1(kJsChoosePaste)), QStringLiteral("CHOSEN"));

    // The clipboard read, the paste into the terminal and the trip across the
    // bridge are all asynchronous, so this waits for the text rather than for a
    // fixed delay.
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < kProbeTimeoutMs) {
        if (QString::fromUtf8(transport.data()).contains(marker))
            break;
        QTest::qWait(50);
    }
    const QString sent = QString::fromUtf8(transport.data());
    QVERIFY2(sent.contains(marker),
             qPrintable(QStringLiteral("choosing Paste sent %1 to the remote side, which does "
                                       "not contain the clipboard's text")
                            .arg(sent.isEmpty() ? QStringLiteral("nothing") : sent)));
#ifndef Q_OS_MACOS
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY(window);
    QVariant focused;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "focusPane",
                                      Q_RETURN_ARG(QVariant, focused)));
    QVERIFY(focused.toBool());
    QVERIFY(waitForJs(QStringLiteral(
        "window.codeharborFocusTerminal();"
        "window.codeharborTerminalDiagnostics().inputFocused ? 'FOCUSED' : 'WAIT'"),
        QStringLiteral("FOCUSED"), kProbeTimeoutMs));
    const QByteArray shortcutMarker("codeharbor-shift-paste-text");
    clipboard->setText(QString::fromLatin1(shortcutMarker));
    QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier | Qt::ShiftModifier);
    QVERIFY(QTest::qWaitFor([&] { return transport.data().contains(shortcutMarker); }, 5000));
#endif
    // Choosing an item closes the menu; nothing else here does.
    QVERIFY2(evalJs(QString::fromLatin1(kJsMenuState)).startsWith(QStringLiteral("menu=0")),
             "the menu stayed open after Paste was chosen");

    m_controller->setTransport(nullptr);
}

// (11) Ctrl+C copies when something is selected, and interrupts when nothing is.
//
// Ctrl+C is how a shell user stops a running command, so it can never simply
// become copy. With text selected, though, there is nothing the user could have
// meant to interrupt — they have just selected something — so it copies, and
// copying clears the selection. That last part is the safety: the very next
// Ctrl+C interrupts, so a forgotten selection costs one keypress, never more.
// Ctrl+Shift+C copies whatever the selection state is.
//
// All three are driven with REAL key presses at the window, and the copy is
// checked on the system clipboard rather than on the page's own account of it.
void TstTerminalPage::copyShortcutReachesTheSystemClipboard()
{
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY2(window != nullptr, "the test shell is not a QQuickWindow");
    if (!QTest::qWaitForWindowExposed(window))
        QSKIP("the window was never exposed, so real input cannot be delivered");
    QVariant focused;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "focusPane",
                                      Q_RETURN_ARG(QVariant, focused)));
    QVERIFY2(focused.toBool(), "the terminal page never took keyboard focus");

    QClipboard* clipboard = QGuiApplication::clipboard();
    QVERIFY2(clipboard != nullptr, "this platform has no clipboard");
    const QString marker = QStringLiteral("copy-shortcut-marker-5150");
    m_controller->ingestOutput(marker.toUtf8() + QByteArrayLiteral("\r\n"));
    QVERIFY2(waitForJs(QString::fromLatin1(kJsScreenText), marker, kProbeTimeoutMs),
             "the copy marker never reached the terminal buffer");
    // A sentinel rather than an empty clipboard: "the marker is not there" is
    // also true of a copy that silently wrote nothing at all.
    const QString sentinel = QStringLiteral("clipboard-untouched-sentinel");

    // WHICH Qt modifier arrives as which browser modifier is measured, not
    // assumed: macOS swaps Control and Command somewhere between QTest and
    // Chromium, and getting the guess backwards would fail this case for a
    // reason that has nothing to do with copying. One harmless press settles it.
    QCOMPARE(evalJs(QString::fromLatin1(kJsInstallKeySpy)), QStringLiteral("SPY"));
    QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
    QString probe;
    QElapsedTimer probeClock;
    probeClock.start();
    while (probeClock.elapsed() < kProbeTimeoutMs) {
        probe = evalJs(QString::fromLatin1(kJsReadKeySpy));
        if (probe.startsWith(QStringLiteral("ctrl=")))
            break;
        QTest::qWait(50);
    }
    qInfo().noquote() << "Qt::ControlModifier reached the page as:" << probe;
    const bool qtControlIsCommand = probe.contains(QStringLiteral("meta=1"));
    QVERIFY2(qtControlIsCommand || probe.contains(QStringLiteral("ctrl=1")),
             qPrintable(QStringLiteral("a key press with Qt::ControlModifier reached the page "
                                       "as neither Control nor Command: %1")
                            .arg(probe)));
    // The browser-side Control key, which is the interrupt's modifier here.
    const Qt::KeyboardModifiers kPlainCtrlC =
        qtControlIsCommand ? Qt::MetaModifier : Qt::ControlModifier;
#ifdef Q_OS_MACOS
    // Copy is Cmd+C, and Ctrl+C is left alone: it is the interrupt whether or
    // not anything is selected.
    const Qt::KeyboardModifiers kExplicitCopy =
        qtControlIsCommand ? Qt::ControlModifier : Qt::MetaModifier;
    constexpr bool kPlainCtrlCCopies = false;
#else
    const Qt::KeyboardModifiers kExplicitCopy = kPlainCtrlC | Qt::ShiftModifier;
    constexpr bool kPlainCtrlCCopies = true;
#endif

    const auto selectEverything = [this]() {
        const QString opened = openTerminalMenu();
        QVERIFY2(opened.startsWith(QStringLiteral("menu=1")), qPrintable(opened));
        QCOMPARE(evalJs(QString::fromLatin1(kJsChooseSelectAll)), QStringLiteral("CHOSEN"));
        QTest::qWait(300);
        QVERIFY2(evalJs(QString::fromLatin1(kJsMenuState)).contains(QStringLiteral("|selection=1")),
                 "Select All left the terminal with no selection");
    };
    const auto waitForClipboard = [clipboard](const QString& needle) {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < kProbeTimeoutMs) {
            if (clipboard->text().contains(needle))
                return true;
            QTest::qWait(50);
        }
        return false;
    };

    // 1. The explicit shortcut copies.
    selectEverything();
    clipboard->setText(sentinel);
    QTest::keyClick(window, Qt::Key_C, kExplicitCopy);
    QVERIFY2(waitForClipboard(marker),
             qPrintable(QStringLiteral("the copy shortcut left the clipboard holding %1")
                            .arg(clipboard->text())));

    // 2. Plain Ctrl+C with a selection: copies where that is the platform's
    //    rule, and takes the selection away so the next press interrupts.
    QBuffer transport;
    QVERIFY(transport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&transport);
    QVERIFY(waitForRendererInputTransport());
    selectEverything();
    clipboard->setText(sentinel);
    QTest::keyClick(window, Qt::Key_C, kPlainCtrlC);
    if (kPlainCtrlCCopies) {
        QVERIFY2(waitForClipboard(marker),
                 qPrintable(QStringLiteral("Ctrl+C with a selection left the clipboard "
                                           "holding %1")
                                .arg(clipboard->text())));
        // Nothing to wait FOR, so this waits for the absence: an interrupt
        // crossing the bridge would have arrived well inside this.
        QTest::qWait(800);
        QVERIFY2(!transport.data().contains('\x03'),
                 "Ctrl+C interrupted the remote program as well as copying");
        QElapsedTimer cleared;
        cleared.start();
        while (cleared.elapsed() < kProbeTimeoutMs) {
            if (evalJs(QString::fromLatin1(kJsMenuState)).contains(QStringLiteral("|selection=0")))
                break;
            QTest::qWait(50);
        }
        QVERIFY2(evalJs(QString::fromLatin1(kJsMenuState)).contains(QStringLiteral("|selection=0")),
                 "copying with Ctrl+C kept the selection, so the next Ctrl+C would copy again "
                 "instead of interrupting");
    }

    // 3. ...and now Ctrl+C is the interrupt again, which is the whole point.
    QTest::keyClick(window, Qt::Key_C, kPlainCtrlC);
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < kProbeTimeoutMs) {
        if (transport.data().contains('\x03'))
            break;
        QTest::qWait(50);
    }
    const QByteArray sent = transport.data();
    m_controller->setTransport(nullptr);
    QVERIFY2(sent.contains('\x03'),
             qPrintable(QStringLiteral("Ctrl+C with nothing selected sent %1 to the remote "
                                       "side instead of the interrupt character")
                            .arg(sent.isEmpty() ? QStringLiteral("nothing")
                                                : QString::fromLatin1(sent.toHex()))));
}

void TstTerminalPage::oscWebLinksOpenOnlyOnModifiedClick()
{
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY(window);
    if (!QTest::qWaitForWindowExposed(window))
        QSKIP("the window was never exposed");

    QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "captureTerminalLink");
    QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "captureTerminalLink");
    const auto handlers = qScopeGuard([] {
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    });
    const auto resetScreen = qScopeGuard([&] {
        m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000l\x1b[2J\x1b[H"));
    });
    m_controller->ingestOutput(QByteArrayLiteral(
        "\x1b[?1000h\x1b[2J\x1b[H"
        "\x1b]8;;https://example.test/pull/20\x07" "CH_LINK_PR_20" "\x1b]8;;\x07"));
    QVERIFY(waitForJs(QString::fromLatin1(kJsScreenText), QStringLiteral("CH_LINK_PR_20"),
                      kProbeTimeoutMs));

    QCOMPARE(evalJs(QString::fromLatin1(kJsInstallInputSpy)), QStringLiteral("SPY"));
    const QPoint reference(window->width() / 2, window->height() / 2 + 40);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, reference);
    QVERIFY(waitForJs(QString::fromLatin1(kJsReadInputSpy), QStringLiteral("mousedown:0"),
                      kProbeTimeoutMs));
    const QStringList geometry =
        evalJs(QString::fromLatin1(kJsGridGeometry)).split(QLatin1Char('|'));
    QCOMPARE(geometry.size(), 6);
    QVERIFY(m_controller->columns() > 0 && m_controller->rows() > 0);
    const QPoint origin = reference + QPoint(geometry[2].toInt() - geometry[0].toInt(),
                                              geometry[3].toInt() - geometry[1].toInt());
    const QPoint link = origin + QPoint(3 * geometry[4].toInt() / m_controller->columns(),
                                       geometry[5].toInt() / (2 * m_controller->rows()));
    QTest::mouseMove(window, link);
    QVERIFY(waitForJs(QStringLiteral("String(!!document.querySelector('.xterm-cursor-pointer'))"),
                      QStringLiteral("true"), kProbeTimeoutMs));

    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, link);
    // QTest injects Qt modifiers directly. The macOS WebEngine runner
    // translates Meta to the DOM's Command modifier for these events.
#ifdef Q_OS_MACOS
    constexpr auto linkModifier = Qt::MetaModifier;
#else
    constexpr auto linkModifier = Qt::ControlModifier;
#endif
    QTest::mouseClick(window, Qt::LeftButton, linkModifier, link);
    const QUrl expected(QStringLiteral("https://example.test/pull/20"));
    QTRY_COMPARE(m_openedLinks, QList<QUrl>{expected});

    // The native boundary must reject non-web URLs even when called directly,
    // bypassing xterm's own OSC protocol filter.
    auto* bridge = m_controller->parent()->findChild<ch::TerminalBridge*>();
    QVERIFY(bridge);
    bridge->openWebLink(QStringLiteral("file:///nonexistent"));
    QCOMPARE(m_openedLinks, QList<QUrl>{expected});
    QCOMPARE(evalJs(QStringLiteral("window.location.href")),
             QStringLiteral("qrc:/codeharbor/web/terminal/index.html"));
}

// (12) REAL mouse input, from Qt, through the QML pane, into the page.
//
// Everything above dispatches events inside the document, which cannot see the
// two things between a user's mouse and that document: TerminalPaneView.qml
// puts a full-size MouseArea over the pane to notice which pane is being worked
// in, and the WebEngineView underneath has a context menu of its own (Reload,
// Back, View Source) that Qt shows unless the request is accepted. Either one
// could swallow the button or cover the page's menu, and neither is reachable
// from JavaScript. So this case clicks the WINDOW.
void TstTerminalPage::realMouseInputTravelsThroughTheQmlPane()
{
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY2(window != nullptr, "the test shell is not a QQuickWindow");
    if (!QTest::qWaitForWindowExposed(window))
        QSKIP("the window was never exposed, so real input cannot be delivered");

    QCOMPARE(evalJs(QString::fromLatin1(kJsInstallInputSpy)), QStringLiteral("SPY"));

    // Well inside the terminal: below the pane header, away from every border.
    const QPoint point(window->width() / 2, window->height() / 2 + 40);

    // The left button must still arrive. It is the control for the claim below
    // and a claim in its own right: the pane's MouseArea observes presses and
    // then declines them, so a press that stopped there would leave the
    // terminal unclickable.
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, point);
    QVERIFY2(waitForJs(QString::fromLatin1(kJsReadInputSpy),
                       QStringLiteral("mousedown:0"), kProbeTimeoutMs),
             qPrintable(QStringLiteral("a real left click never reached the terminal page; "
                                       "the page saw: %1")
                            .arg(evalJs(QString::fromLatin1(kJsReadInputSpy)))));

    // That press is also the ruler for the drags below: it is the one point
    // whose position is known in BOTH coordinate systems, so it is what turns
    // the grid's page rectangle into window coordinates to aim at. Measured now
    // rather than later because every press the page sees — including the
    // synthetic one below — moves the point the probe reads.
    const QStringList gridGeometry =
        evalJs(QString::fromLatin1(kJsGridGeometry)).split(QLatin1Char('|'));
    QVERIFY2(gridGeometry.size() == 6,
             qPrintable(QStringLiteral("the grid geometry probe replied %1")
                            .arg(gridGeometry.join(QLatin1Char('|')))));
    const QPoint gridOrigin =
        point - QPoint(gridGeometry.at(0).toInt(), gridGeometry.at(1).toInt());
    const QRect grid(gridGeometry.at(2).toInt(), gridGeometry.at(3).toInt(),
                     gridGeometry.at(4).toInt(), gridGeometry.at(5).toInt());
    QVERIFY2(grid.width() > 80 && grid.height() > 40,
             qPrintable(QStringLiteral("the character grid is %1x%2, which is too small to drag "
                                       "across")
                            .arg(grid.width())
                            .arg(grid.height())));

    // The selection the user asked for, made with real input.
    //
    // Mouse reporting is switched on first, because that is the state that
    // makes this interesting: with a program holding the mouse, xterm.js on its
    // own would give a plain drag to that program and keep the modifier for the
    // page's selection. This pane inverts exactly that decision (see the page's
    // mouse.ts), so the plain drag below is the page's and the modified one is
    // the program's. The screen is filled first so the drag crosses real
    // characters rather than blank cells.
    for (int line = 0; line < 24; ++line) {
        m_controller->ingestOutput(
            QByteArrayLiteral("selectable terminal text on a line of its own\r\n"));
    }
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000h\x1b[?1006h"));
    QTest::qWait(500);
    // An earlier case leaves the whole screen selected; a plain press drops it,
    // so what this case observes can only be what this case selected.
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000l"));
    QTest::qWait(200);
    QCOMPARE(evalJs(QString::fromLatin1(kJsPlainLeftPress)), QStringLiteral("PRESSED"));
    QTest::qWait(200);
    QVERIFY2(evalJs(QString::fromLatin1(kJsMenuState)).contains(QStringLiteral("|selection=0")),
             "the terminal still held a selection, so the drag below would prove nothing");
    // Reporting back on, and WAITED FOR rather than slept on: the page only
    // inverts the drag while a program is actually asking for the mouse, so a
    // drag dispatched before the DECSET had crossed the bridge would exercise
    // the plain xterm.js rule and quietly assert the opposite of this case.
    //
    // BOTH sequences, because that is what tmux sends: ?1000h asks for the
    // reports and ?1006h asks for them in the SGR encoding, which is plain text
    // and reaches the transport the same way a keystroke does. The other half of
    // that choice — ?1000h alone, leaving xterm.js on its default X10 encoding,
    // whose reports leave the emulator as BINARY data — is the case below.
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000h\x1b[?1006h"));
    QString mouseState;
    QElapsedTimer mouseClock;
    mouseClock.start();
    while (mouseClock.elapsed() < kProbeTimeoutMs) {
        mouseState = evalJs(QString::fromLatin1(kJsMenuState));
        if (mouseState.contains(QStringLiteral("|mouse=vt200")))
            break;
        QTest::qWait(50);
    }
    QVERIFY2(mouseState.contains(QStringLiteral("|mouse=vt200")),
             qPrintable(QStringLiteral("the program's request for the mouse never reached the "
                                       "page, so neither drag below would mean anything: %1")
                            .arg(mouseState)));

    // WriteOnly for the same reason as the cases above: a readable QBuffer
    // would feed everything written into it back to the controller as terminal
    // output. It is what proves the modified drag really did reach the program.
    QBuffer mouseTransport;
    QVERIFY(mouseTransport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&mouseTransport);
    QVERIFY(waitForRendererInputTransport());

    // The modifier is not the same everywhere, and that is xterm.js's rule, not
    // this application's: its force-selection decision reads Alt (the Option
    // key) on macOS and Shift on every other platform. The page inverts the
    // sense of that one flag, so the key that used to be the only way to select
    // is now the way to hand a drag over. A test that hardcoded Shift would
    // pass on Linux and fail on macOS for the correct reason.
#ifdef Q_OS_MACOS
    constexpr Qt::KeyboardModifier kRemoteMouseModifier = Qt::AltModifier;
#else
    constexpr Qt::KeyboardModifier kRemoteMouseModifier = Qt::ShiftModifier;
#endif
    // Both ends are cells of the grid, converted into the window's coordinates.
    const QPoint dragStart =
        gridOrigin + QPoint(grid.left() + 6, grid.top() + grid.height() / 3);
    const QPoint dragEnd =
        gridOrigin + QPoint(grid.left() + grid.width() * 3 / 4,
                            grid.top() + grid.height() * 2 / 3);
    const auto dragAcrossTheScreen = [window, dragStart, dragEnd](
                                         Qt::KeyboardModifiers modifiers) {
        QTest::mousePress(window, Qt::LeftButton, modifiers, dragStart);
        for (int step = 1; step <= 6; ++step) {
            QTest::mouseMove(window, dragStart + (dragEnd - dragStart) * step / 6);
            QTest::qWait(30);
        }
        QTest::mouseRelease(window, Qt::LeftButton, modifiers, dragEnd);
    };

    // The modified drag belongs to the program. It has to arrive there as a
    // mouse report, and it must leave nothing selected on the page: giving the
    // mouse away is the whole of what the modifier buys.
    dragAcrossTheScreen(kRemoteMouseModifier);
    QElapsedTimer reportClock;
    reportClock.start();
    while (reportClock.elapsed() < kProbeTimeoutMs && mouseTransport.data().isEmpty())
        QTest::qWait(50);
    QVERIFY2(!mouseTransport.data().isEmpty(),
             qPrintable(QStringLiteral("a real modified drag sent nothing to the remote side, so "
                                       "the program never got the mouse it was asking for (the "
                                       "page reports %1)")
                            .arg(evalJs(QString::fromLatin1(kJsMenuState)))));
    const QString handedOver = evalJs(QString::fromLatin1(kJsMenuState));
    QVERIFY2(handedOver.contains(QStringLiteral("|selection=0")),
             qPrintable(QStringLiteral("a modified drag was meant for the program but selected "
                                       "on the page as well: %1")
                            .arg(handedOver)));
    const qsizetype reportedBytes = mouseTransport.data().size();

    // The plain drag is the page's, and this is the claim the inversion exists
    // for: it selects here rather than going to the program.
    dragAcrossTheScreen(Qt::NoModifier);
    QString dragged;
    QElapsedTimer dragClock;
    dragClock.start();
    while (dragClock.elapsed() < kProbeTimeoutMs) {
        dragged = evalJs(QString::fromLatin1(kJsMenuState));
        if (dragged.contains(QStringLiteral("|selection=1")))
            break;
        QTest::qWait(50);
    }
    QVERIFY2(dragged.contains(QStringLiteral("|selection=1")),
             qPrintable(QStringLiteral("a real plain drag left no selection behind: %1")
                            .arg(dragged)));
    // The complaint that started this: the selection disappeared the moment the
    // button came up. A second later it must still be there.
    QTest::qWait(1200);
    QVERIFY2(evalJs(QString::fromLatin1(kJsMenuState)).contains(QStringLiteral("|selection=1")),
             "the selection was dropped shortly after the button was released");
    // And not one byte of it reached the program, which is the other half of
    // the same decision.
    QVERIFY2(mouseTransport.data().size() == reportedBytes,
             qPrintable(QStringLiteral("a plain drag reported %1 to the remote side instead of "
                                       "selecting on the page")
                            .arg(QString::fromLatin1(
                                mouseTransport.data().mid(reportedBytes).toHex()))));
    m_controller->setTransport(nullptr);
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1006l\x1b[?1000l"));
    // And the right button opens the page's own menu, from a real press.
    QCOMPARE(evalJs(QString::fromLatin1(kJsInstallInputSpy)), QStringLiteral("SPY"));
    QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, point);
    QString state;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < kProbeTimeoutMs) {
        state = evalJs(QString::fromLatin1(kJsMenuState));
        if (state.startsWith(QStringLiteral("menu=1")))
            break;
        QTest::qWait(50);
    }
    const QString seen = evalJs(QString::fromLatin1(kJsReadInputSpy));
    qInfo().noquote() << "the page saw, from real input:" << seen;
    QVERIFY2(state.startsWith(QStringLiteral("menu=1")) && state.contains(QStringLiteral("|open=1")),
             qPrintable(QStringLiteral("a real right click did not open the page's menu "
                                       "(state %1; the page saw %2)")
                            .arg(state, seen)));

    // ...and the menu can be USED with real input, which the synthetic case
    // above cannot show: a browser refuses some commands — the clipboard is the
    // obvious one — unless the click that asked for them was a real one. The
    // window and the page do not share a coordinate system, so the offset
    // between them is taken from the press that has just been delivered.
    const QStringList geometry =
        evalJs(QString::fromLatin1(kJsPasteItemGeometry)).split(QLatin1Char('|'));
    QVERIFY2(geometry.size() == 4,
             qPrintable(QStringLiteral("the menu geometry probe replied %1")
                            .arg(geometry.join(QLatin1Char('|')))));
    const QPoint pageOrigin = point - QPoint(geometry.at(0).toInt(), geometry.at(1).toInt());
    const QPoint pasteItem = pageOrigin + QPoint(geometry.at(2).toInt(), geometry.at(3).toInt());

    QClipboard* clipboard = QGuiApplication::clipboard();
    QVERIFY(clipboard != nullptr);
    const QString marker = QStringLiteral("codeharbor-real-click-paste-8823");
    clipboard->setText(marker);
    QBuffer transport;
    QVERIFY(transport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&transport);
    QVERIFY(waitForRendererInputTransport());

    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, pasteItem);
    QElapsedTimer pasteClock;
    pasteClock.start();
    while (pasteClock.elapsed() < kProbeTimeoutMs) {
        if (QString::fromUtf8(transport.data()).contains(marker))
            break;
        QTest::qWait(50);
    }
    const QString pasted = QString::fromUtf8(transport.data());
    m_controller->setTransport(nullptr);
    QVERIFY2(pasted.contains(marker),
             qPrintable(QStringLiteral("a real click on the menu's Paste item sent %1 to the "
                                       "remote side, which does not contain the clipboard's "
                                       "text (item at %2,%3 in the window)")
                            .arg(pasted.isEmpty() ? QStringLiteral("nothing") : pasted)
                            .arg(pasteItem.x())
                            .arg(pasteItem.y())));

    closeTerminalMenu();
}

// (13) THE OTHER MOUSE ENCODING, with REAL input again.
//
// The case above negotiates ?1000h AND ?1006h, which is what tmux does, and a
// report in the SGR encoding ?1006h asks for is plain text: it leaves the
// emulator through the same data path a keystroke takes. This case negotiates
// ?1000h ALONE and deliberately leaves the encoding at xterm.js's default X10,
// where a report is CSI M followed by three single bytes that can each exceed
// 0x7f. xterm.js hands those to the page as a BINARY event instead
// (CoreMouseService's triggerBinaryEvent), and the page used to have nowhere to
// put them, so a modifier-drag under this encoding reached the remote program as
// nothing at all. The promise the pane makes — the modifier hands the mouse to
// the program — must not depend on which encoding that program asked for.
//
// The bytes are asserted, not merely counted: the byte-safe route exists because
// the text route would UTF-8 encode a coordinate above 0x7f into two bytes, and
// a report of the expected length with the expected coordinate byte is what
// rules that out.
void TstTerminalPage::x10MouseReportsReachTheRemoteSideAsBytes()
{
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY2(window != nullptr, "the test shell is not a QQuickWindow");
    if (!QTest::qWaitForWindowExposed(window))
        QSKIP("the window was never exposed, so real input cannot be delivered");

    // Widened for the length of this case, then restored. The POINT of the
    // byte-safe route is a coordinate byte above 0x7f, and the encoding puts one
    // there only past column 95: the shell window's default 900 px is 85 columns
    // wide, so at that size the report would be all-ASCII and would have
    // survived the text path too. A machine whose cell metrics still leave the
    // grid narrower than that is handled below rather than failed, since the
    // dropped report is proven either way.
    const int windowWidth = window->width();
    const int windowHeight = window->height();
    bool restored = false;
    const auto restoreCase = qScopeGuard([&]() {
        if (!restored) {
            m_controller->setTransport(nullptr);
            m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000l"));
            window->resize(windowWidth, windowHeight);
        }
    });
    window->resize(1200, windowHeight);
    QElapsedTimer fitClock;
    fitClock.start();
    while (fitClock.elapsed() < kProbeTimeoutMs && m_controller->columns() <= 97)
        QTest::qWait(50);

    // Start from no reporting at all. ?1006l is the load-bearing half: it puts
    // the encoding back to DEFAULT after the case above negotiated SGR, and
    // without it this case would quietly re-test that same text path.
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000l\x1b[?1006l"));
    QVERIFY2(waitForJs(QString::fromLatin1(kJsMenuState), QStringLiteral("|mouse=none"),
                       kProbeTimeoutMs),
             "the page never gave the mouse back, so this case could not start from a known "
             "encoding");

    QCOMPARE(evalJs(QString::fromLatin1(kJsInstallInputSpy)), QStringLiteral("SPY"));

    // One real press, for the same two reasons as the case above: it is the only
    // point whose position is known in BOTH the window's and the page's
    // coordinates, and with reporting off it also drops whatever selection an
    // earlier case left behind.
    const QPoint point(window->width() / 2, window->height() / 2 + 40);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, point);
    QVERIFY2(waitForJs(QString::fromLatin1(kJsReadInputSpy), QStringLiteral("mousedown:0"),
                       kProbeTimeoutMs),
             qPrintable(QStringLiteral("a real left click never reached the terminal page; "
                                       "the page saw: %1")
                            .arg(evalJs(QString::fromLatin1(kJsReadInputSpy)))));

    const QStringList gridGeometry =
        evalJs(QString::fromLatin1(kJsGridGeometry)).split(QLatin1Char('|'));
    QVERIFY2(gridGeometry.size() == 6,
             qPrintable(QStringLiteral("the grid geometry probe replied %1")
                            .arg(gridGeometry.join(QLatin1Char('|')))));
    const QPoint gridOrigin =
        point - QPoint(gridGeometry.at(0).toInt(), gridGeometry.at(1).toInt());
    const QRect grid(gridGeometry.at(2).toInt(), gridGeometry.at(3).toInt(),
                     gridGeometry.at(4).toInt(), gridGeometry.at(5).toInt());
    QVERIFY2(grid.width() > 80 && grid.height() > 40,
             qPrintable(QStringLiteral("the character grid is %1x%2, which is too small to drag "
                                       "across")
                            .arg(grid.width())
                            .arg(grid.height())));

    // Reporting on, and WAITED FOR: the page only inverts the drag while a
    // program is actually asking for the mouse, so a drag dispatched before the
    // DECSET had crossed the bridge would exercise the plain xterm.js rule.
    // ONLY ?1000h — no ?1006h anywhere in this case.
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000h"));
    QVERIFY2(waitForJs(QString::fromLatin1(kJsMenuState), QStringLiteral("|mouse=vt200"),
                       kProbeTimeoutMs),
             "the program's request for the mouse never reached the page, so the drag below "
             "would mean nothing");

    // WriteOnly for the same reason as everywhere else here: a readable QBuffer
    // feeds everything written into it back to the controller as output.
    QBuffer mouseTransport;
    QVERIFY(mouseTransport.open(QIODevice::WriteOnly));
    m_controller->setTransport(&mouseTransport);
    QVERIFY(waitForRendererInputTransport());
    // Native focus and textarea focus are separate from input ownership. Do
    // not use another click to establish either, and do not assume the mode
    // barrier above acknowledged this newer transport generation.
    window->requestActivate();
    QVariant focused;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "focusPane",
                                      Q_RETURN_ARG(QVariant, focused)));
    QVERIFY(focused.toBool());
    QCOMPARE(evalJs(QStringLiteral(
                 "(function () { if (!window.codeharborFocusTerminal) return 'NO_FOCUS';"
                 " window.codeharborFocusTerminal(); return 'REQUESTED'; })()")),
             QStringLiteral("REQUESTED"));
    QVERIFY2(waitForJs(QStringLiteral(
                          "(function () { var state = window.codeharborTerminalDiagnostics();"
                          " return state.inputFocused ? 'FOCUSED' : JSON.stringify(state); })()"),
                       QStringLiteral("FOCUSED"), kProbeTimeoutMs),
             "the helper textarea did not acquire focus before the X10 gesture");
    QCOMPARE(evalJs(QString::fromLatin1(kJsInstallInputSpy)), QStringLiteral("SPY"));
    QSignalSpy inputErrors(&m_factory, &TerminalFactory::error);
    const QString diagnosticProbe = QStringLiteral(
        "JSON.stringify({events: window.__chInputDetails,"
        " state: window.codeharborTerminalDiagnostics()})");

    // xterm.js's own force-selection decision reads Alt on macOS and Shift
    // everywhere else, and this page inverts the sense of that one flag, so the
    // modifier below is what hands the gesture to the program.
#ifdef Q_OS_MACOS
    constexpr Qt::KeyboardModifier kRemoteMouseModifier = Qt::AltModifier;
#else
    constexpr Qt::KeyboardModifier kRemoteMouseModifier = Qt::ShiftModifier;
#endif
    // Straight across one row, and as far right as the grid goes: the column is
    // what puts a byte above 0x7f into the report on any pane wider than 95
    // cells, which is the byte a UTF-8 encode would have split in two. Six
    // pixels of slack at each end keep the press and the release inside the
    // screen element — xterm.js refuses to report a point outside it.
    const QPoint dragStart = gridOrigin + QPoint(grid.left() + 6, grid.top() + grid.height() / 2);
    const QPoint dragEnd =
        gridOrigin + QPoint(grid.left() + grid.width() - 6, grid.top() + grid.height() / 2);
    bool pressed = true;
    const auto releaseHeldButton = qScopeGuard([&]() {
        if (pressed)
            QTest::mouseRelease(window, Qt::LeftButton, kRemoteMouseModifier, dragEnd);
    });
    QTest::mousePress(window, Qt::LeftButton, kRemoteMouseModifier, dragStart);
    QVERIFY2(waitForJs(QString::fromLatin1(kJsReadInputSpy), QStringLiteral("mousedown:0"),
                       kProbeTimeoutMs),
             qPrintable(QStringLiteral("Qt press did not reach the DOM: %1")
                            .arg(evalJs(diagnosticProbe))));
    QElapsedTimer pressClock;
    pressClock.start();
    while (pressClock.elapsed() < kProbeTimeoutMs && mouseTransport.data().size() < 6)
        QTest::qWait(50);
    QVERIFY2(mouseTransport.data().size() == 6,
             qPrintable(QStringLiteral("the press did not produce its six-byte X10 report "
                                       "before release (bytes=%1, input errors=%2): %3")
                            .arg(QString::fromLatin1(mouseTransport.data().toHex(' ')))
                            .arg(inputErrors.count())
                            .arg(evalJs(diagnosticProbe))));
    QCOMPARE(mouseTransport.data().left(4), QByteArrayLiteral("\x1b[M\x20"));
    for (int step = 1; step <= 6; ++step) {
        QTest::mouseMove(window, dragStart + (dragEnd - dragStart) * step / 6);
        QTest::qWait(30);
    }
    QTest::mouseRelease(window, Qt::LeftButton, kRemoteMouseModifier, dragEnd);
    pressed = false;

    QElapsedTimer reportClock;
    reportClock.start();
    while (reportClock.elapsed() < kProbeTimeoutMs && mouseTransport.data().size() < 12)
        QTest::qWait(50);
    const QByteArray reports = mouseTransport.data();
    m_controller->setTransport(nullptr);
    m_controller->ingestOutput(QByteArrayLiteral("\x1b[?1000l"));
    // Read the width the reports were produced at BEFORE handing the window
    // back: the restore re-fits the grid, and the assertions below are about the
    // pane the drag actually crossed.
    const int reportedColumns = m_controller->columns();
    window->resize(windowWidth, windowHeight);
    restored = true;
    qInfo().noquote() << "X10 reports on the transport:" << reports.toHex(' ') << "from a"
                      << reportedColumns << "column pane";
    QVERIFY2(!reports.isEmpty(),
             qPrintable(QStringLiteral("a real modified drag under the X10 encoding sent nothing "
                                       "to the remote side: the report was dropped between the "
                                       "emulator and the PTY (the page reports %1)")
                            .arg(evalJs(QString::fromLatin1(kJsMenuState)))));

    // Exactly the press and the release, six bytes each. The VT200 protocol
    // ?1000h selects reports neither movement nor drag, so there is nothing else
    // this gesture may have produced — and twelve bytes is also what proves the
    // coordinates were not UTF-8 encoded on the way out.
    QCOMPARE(reports.size(), 12);
    const QByteArray press = reports.left(6);
    const QByteArray release = reports.mid(6);
    // CSI M, then the event code: 0x20 is button 1 with no modifier (the page
    // spent the modifier on reaching the program and does not pass it on), and
    // 0x23 is the release, which this encoding cannot attribute to a button.
    QCOMPARE(press.left(4), QByteArrayLiteral("\x1b[M\x20"));
    QCOMPARE(release.left(4), QByteArrayLiteral("\x1b[M\x23"));
    const auto column = [](const QByteArray& report) {
        return static_cast<int>(static_cast<unsigned char>(report.at(4)));
    };
    const auto row = [](const QByteArray& report) {
        return static_cast<int>(static_cast<unsigned char>(report.at(5)));
    };
    // 0x21 is column/row 1; anything below it is not a cell of the grid.
    QVERIFY2(column(press) >= 0x21 && row(press) >= 0x21 && column(release) >= 0x21
                 && row(release) >= 0x21,
             qPrintable(QStringLiteral("the reports carry coordinates outside the grid: %1")
                            .arg(QString::fromLatin1(reports.toHex(' ')))));
    // The drag ran left to right along one row, and the reports have to say so.
    QVERIFY2(column(release) > column(press),
             qPrintable(QStringLiteral("the release was reported at column %1, at or left of the "
                                       "press at %2, so this was not the drag that was performed")
                            .arg(column(release) - 0x20)
                            .arg(column(press) - 0x20)));
    QCOMPARE(row(release), row(press));
    // And the point of the byte-safe route, on any pane wide enough to reach a
    // coordinate the text route would have mangled: the drag ends within two
    // columns of the right edge, so a pane of 98 columns or more must report a
    // column byte above 0x7f — which arrived as ONE byte, since the whole report
    // is six.
    if (reportedColumns > 97) {
        QVERIFY2(column(release) > 0x7f,
                 qPrintable(QStringLiteral("a drag to the right edge of a %1 column pane reported "
                                           "column byte 0x%2, which is inside ASCII: the report "
                                           "did not come from the far side of the grid")
                                .arg(reportedColumns)
                                .arg(column(release), 2, 16, QLatin1Char('0'))));
    } else {
        qInfo("the pane is only %d columns wide, too narrow for a coordinate byte above 0x7f",
              reportedColumns);
    }
}

bool TstTerminalPage::pasteUntilScreenContains(const QString& line, const QString& needle,
                                               int timeoutMs)
{
    // JSON-encode the payload so quotes/newlines in the command cannot break
    // the injected script.
    const QString script =
        QString::fromLatin1(kJsPasteTemplate)
            .arg(QString::fromUtf8(
                QJsonDocument(QJsonArray{line}).toJson(QJsonDocument::Compact))
                     .mid(1)
                     .chopped(1));

    QElapsedTimer clock;
    clock.start();
    qint64 nextPaste = 0;
    QString screen;
    while (clock.elapsed() < timeoutMs) {
        if (clock.elapsed() >= nextPaste) {
            const QString pasted = evalJs(script);
            if (pasted != QStringLiteral("PASTED")) {
                qWarning().noquote() << "paste probe failed:" << pasted;
                return false;
            }
            // The line is only inserted, never submitted: readline's bracketed
            // paste (on by default in bash 5) deliberately treats a pasted
            // newline as literal text. Enter is a real keystroke, so it is sent
            // as one — the same keydown path a user's Return takes.
            const QString submitted = evalJs(QString::fromLatin1(kJsPressEnter));
            if (submitted != QStringLiteral("SENT")) {
                qWarning().noquote() << "enter probe failed:" << submitted;
                return false;
            }
            nextPaste = clock.elapsed() + 5000;
        }
        QTest::qWait(250);
        screen = evalJs(QString::fromLatin1(kJsScreenText));
        if (screen.contains(needle))
            return true;
    }
    qWarning().noquote() << "screen never showed" << needle << "last:" << screen.right(400);
    return false;
}

// (10) The whole slice in one go: a REAL remote shell rendered by the REAL pane.
// The pane attaches through its own attachNow() (the button a user presses),
// the PTY runs a real tmux session on the fixture server, and the command is
// "typed" into xterm from the PAGE — so the marker on screen can only have come
// from the remote shell, through libssh, the controller, the bridge and
// xterm.js.
//
// The pane is built the way production builds one: its layout leaf carries a
// `terminal_panes` row id (SPEC 5.2), minted here against the real codeharbord,
// and the pane resolves its tmux target FROM that row. A pane with no row id
// has no identity and deliberately attaches nothing — so the factory is given a
// real workspace and server id, exactly as main.cpp gives it one.
void TstTerminalPage::livePaneRendersARealRemoteShell()
{
    if (qEnvironmentVariableIsEmpty("CH_LIVE_SSH"))
        QSKIP("CH_LIVE_SSH is not set; live pane gate skipped");
    if (!SshConnectionPool::libsshAvailable())
        QSKIP("built without libssh; live pane gate skipped");

    // Connects the SSH session AND wires codeharbord over it, because this case
    // needs both: the PTY channel for the shell, and the workspace RPC for the
    // pane's identity.
    ch::AgentStatusMonitor monitor;
    ch::SessionBootstrap boot(&m_pool, &m_client, &monitor);
    boot.setReconnectEnabled(false); // reconnect would fight the teardown below
    QVERIFY2(boot.connectAndWireFromEnvironment(),
             "connectAndWireFromEnvironment failed");
    QCOMPARE(m_pool.state(), SshConnectionPool::State::Connected);

    ch::WorkspaceDb db(&m_client);
    const QString serverId =
        QStringLiteral("tst-tp-%1").arg(QCoreApplication::applicationPid());

    std::optional<ch::Group> group;
    std::optional<ch::RpcError> failure;
    db.createGroup(ch::CreateGroupParams{.serverId = ch::ServerId{serverId},
                                         .name = QStringLiteral("tst_terminalpage")},
                   [&](std::optional<ch::Group> g, std::optional<ch::RpcError> e) {
                       group = g;
                       failure = e;
                   });
    QTRY_VERIFY_WITH_TIMEOUT(group.has_value() || failure.has_value(), 15000);
    QVERIFY2(group.has_value(), qPrintable(failure ? failure->message : QString()));

    std::optional<ch::DevSession> session;
    db.createSession(ch::CreateSessionParams{.serverId = ch::ServerId{serverId},
                                             .groupId = group->id,
                                             .name = QStringLiteral("pane probe"),
                                             .repositoryRoot =
                                                 qEnvironmentVariable("CH_LIVE_REPO")},
                     [&](std::optional<ch::DevSession> s, std::optional<ch::RpcError> e) {
                         session = s;
                         failure = e;
                     });
    QTRY_VERIFY_WITH_TIMEOUT(session.has_value() || failure.has_value(), 15000);
    QVERIFY2(session.has_value(), qPrintable(failure ? failure->message : QString()));

    // The pane's identity. Unique per run by construction — a row id is minted
    // fresh and never recycled — so repeat runs cannot inherit a stale tmux
    // session, which is what the hand-rolled unique label used to be for.
    const QString terminalId = QStringLiteral("terminal-1");
    std::optional<ch::TerminalPane> row;
    db.createTerminalPane(
        ch::CreateTerminalPaneParams{.serverId = ch::ServerId{serverId},
                                     .devSessionId = session->id,
                                     .name = terminalId},
        [&](std::optional<ch::TerminalPane> p, std::optional<ch::RpcError> e) {
            row = p;
            failure = e;
        });
    QTRY_VERIFY_WITH_TIMEOUT(row.has_value() || failure.has_value(), 15000);
    QVERIFY2(row.has_value(), qPrintable(failure ? failure->message : QString()));
    QVERIFY(!row->id.value.isEmpty());
    // The server minted the tmux target from the row id; the client never
    // composes one.
    QVERIFY(!row->tmuxTarget.isEmpty());

    m_factory.setWorkspace(&db);
    m_factory.setServerId(serverId);
    m_factory.setWorkspaceReady(true);

    QVariant setSession;
    QVERIFY(QMetaObject::invokeMethod(
        m_window.get(), "openPane", Q_RETURN_ARG(QVariant, setSession),
        Q_ARG(QVariant, session->id.value), Q_ARG(QVariant, terminalId),
        Q_ARG(QVariant, qEnvironmentVariable("CH_LIVE_REPO")),
        Q_ARG(QVariant, row->id.value)));
    QCOMPARE(setSession.toString(), QStringLiteral("ready"));

    // A fresh pane means a fresh controller and a fresh page.
    QVariant controller;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "paneController",
                                      Q_RETURN_ARG(QVariant, controller)));
    m_controller = controller.value<TerminalController*>();
    QVERIFY(m_controller != nullptr);

    // Resolving the row is a round trip, so the attach happens on the answer
    // rather than inside openPane(). What must be true is that the pane ends up
    // attached to the target the SERVER minted for its row — not to anything
    // the client composed, and not to a target derived from the slot label.
    QTRY_VERIFY_WITH_TIMEOUT(!m_factory.targetFor(m_controller).isEmpty(), 20000);
    QCOMPARE(m_factory.targetFor(m_controller), row->tmuxTarget);

    QVariant loaded;
    QTRY_VERIFY_WITH_TIMEOUT(
        QMetaObject::invokeMethod(m_window.get(), "paneLoaded", Q_RETURN_ARG(QVariant, loaded))
            && loaded.toBool(),
        kPageLoadTimeoutMs);

    // tmux drawing itself into the pane is the shell coming up, and the page is
    // where we look for it — not the controller.
    QTRY_VERIFY_WITH_TIMEOUT(m_controller->state() == TerminalState::Ready, kPageLoadTimeoutMs);
    QVERIFY2(waitForJs(QString::fromLatin1(kJsStatus), ch::toString(TerminalState::Ready),
                       kProbeTimeoutMs),
             "the live pane never reported Ready to the page");

    const QString marker = QStringLiteral("CH_PANE_MARKER_") + row->id.value.left(8);
    // printf, not echo: the pasted line carries "%s_%s", the OUTPUT carries the
    // joined marker, so xterm echoing our own keystrokes cannot satisfy this.
    const QString command =
        QStringLiteral("printf '%s_%s\\n' CH_PANE MARKER_") + row->id.value.left(8);
    QVERIFY2(pasteUntilScreenContains(command, marker, 60000),
             qPrintable(QStringLiteral("the remote marker %1 never appeared on the pane's screen")
                            .arg(marker)));
    qInfo().noquote() << "live pane rendered remote output:" << marker;

    // The renderer's real geometry reached the remote PTY, not the 80x24
    // fallback: ask tmux itself what size its client has.
    const QString sizeProbe =
        QStringLiteral("tmux display-message -p 'CHSIZE=#{client_width}x#{client_height}'");
    const QString expected = QStringLiteral("CHSIZE=%1x%2")
                                 .arg(m_controller->columns())
                                 .arg(m_controller->rows());
    QVERIFY2(pasteUntilScreenContains(sizeProbe, expected, 60000),
             qPrintable(QStringLiteral("the remote PTY never reported %1").arg(expected)));
    qInfo().noquote() << "remote tmux client size matches the renderer:" << expected;

    // Deliver a desktop URL drop to the same Qt window that hosts Chromium.
    // The test shell reads the pasted arguments only when we send Enter.
    auto* window = qobject_cast<QQuickWindow*>(m_window.get());
    QVERIFY(window);
    QTemporaryDir dropped;
    QVERIFY(dropped.isValid());
    const QString textPath = dropped.filePath(QStringLiteral("source note.txt"));
    const QString imagePath = dropped.filePath(QStringLiteral("image.png"));
    const QString emptyPath = dropped.filePath(QStringLiteral("empty.txt"));
    const QByteArray png = QByteArray::fromBase64(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jR1sAAAAASUVORK5CYII=");
    auto writeLocal = [](const QString& path, const QByteArray& bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    QVERIFY(writeLocal(textPath, "drop-file-data"));
    QVERIFY(writeLocal(imagePath, png));
    QVERIFY(writeLocal(emptyPath, ""));

    QVERIFY(pasteUntilScreenContains(
        QStringLiteral("ch_drop_probe() { for f do "
                       "printf 'CHFILE=%s\\n' \"${f##*/}\"; "
                       "od -An -v -tx1 \"$f\"; "
                       "rm -f \"$f\"; rmdir \"${f%/*}\"; done; "
                       "printf 'CHDROP_%s\\n' DONE; }; printf 'CHDROP_%s\\n' READY"),
        QStringLiteral("CHDROP_READY"), kProbeTimeoutMs));
    QCOMPARE(evalJs(QStringLiteral(
        "window.codeharborPastePaths('ch_drop_probe ',"
        "window.codeharborTerminalDiagnostics().inputGeneration) ? 'PASTED' : 'NO'")),
        QStringLiteral("PASTED"));

    auto dropUrls = [window](const QList<QUrl>& urls) {
        QMimeData mime;
        mime.setUrls(urls);
        const QPoint pos(window->width() / 2, window->height() / 2);
        QDragEnterEvent enter(pos, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(window, &enter);
        QDropEvent drop(pos, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(window, &drop);
        return drop.isAccepted() && drop.dropAction() == Qt::CopyAction;
    };
    QSignalSpy staged(&m_factory, &TerminalFactory::filesStaged);
    QVERIFY(dropUrls({QUrl::fromLocalFile(textPath), QUrl::fromLocalFile(imagePath),
                      QUrl::fromLocalFile(emptyPath)}));
    QTRY_COMPARE_WITH_TIMEOUT(staged.size(), 1, kProbeTimeoutMs);
    QVERIFY2(staged.at(0).at(2).toString().isEmpty(),
             qPrintable(staged.at(0).at(2).toString()));
    QVERIFY(waitForJs(QString::fromLatin1(kJsScreenText), QStringLiteral("/empty.txt"),
                      kProbeTimeoutMs));
    QVERIFY(!evalJs(QString::fromLatin1(kJsScreenText)).contains(QStringLiteral("CHDROP_DONE")));
    QCOMPARE(evalJs(QString::fromLatin1(kJsPressEnter)), QStringLiteral("SENT"));
    QVERIFY(waitForJs(QString::fromLatin1(kJsScreenText), QStringLiteral("CHDROP_DONE"),
                      kProbeTimeoutMs));
    const QString dropScreen = evalJs(QString::fromLatin1(kJsScreenText));
    QVERIFY(dropScreen.contains(QStringLiteral("CHFILE=source_note.txt")));
    QVERIFY(dropScreen.contains(QStringLiteral("64 72 6f 70 2d 66 69 6c 65 2d 64 61 74 61")));
    QVERIFY(dropScreen.contains(QStringLiteral("CHFILE=image.png")));
    for (qsizetype offset = 0; offset < png.size(); offset += 16) {
        const QString hex = QString::fromLatin1(png.mid(offset, 16).toHex(' '));
        QVERIFY2(dropScreen.contains(hex), qPrintable(dropScreen));
    }
    QVERIFY(dropScreen.contains(QStringLiteral("CHFILE=empty.txt")));

    QVERIFY(dropUrls({QUrl::fromLocalFile(dropped.path())}));
    QTRY_COMPARE_WITH_TIMEOUT(staged.size(), 2, kProbeTimeoutMs);
    QVERIFY(staged.at(1).at(1).toString().isEmpty());
    QVERIFY(staged.at(1).at(2).toString().contains(QStringLiteral("Could not read")));

    QImage clipboardImage(2, 2, QImage::Format_RGB32);
    clipboardImage.fill(Qt::red);
    QGuiApplication::clipboard()->setImage(clipboardImage);

    QVERIFY(pasteUntilScreenContains(
        QStringLiteral("ch_clip_probe() { "
                       "printf 'CHCLIP_%s ' \"$1\"; od -An -N 8 -tx1 \"$2\"; "
                       "rm -f \"$2\"; rmdir \"${2%/*}\"; }; printf 'CHCLIP_%s\\n' READY"),
        QStringLiteral("CHCLIP_READY"), kProbeTimeoutMs));
    QVariant focused;
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "focusPane",
                                      Q_RETURN_ARG(QVariant, focused)));
    QVERIFY(focused.toBool());
    // QTest's Meta modifier reaches WebEngine as Command on macOS.
#ifdef Q_OS_MACOS
    const QList<Qt::KeyboardModifiers> shortcuts{Qt::MetaModifier};
#else
    const QList<Qt::KeyboardModifiers> shortcuts{Qt::ControlModifier,
                                                Qt::ControlModifier | Qt::ShiftModifier};
#endif
    for (qsizetype i = 0; i <= shortcuts.size(); ++i) {
        const qsizetype previousUploads = staged.size();
        QCOMPARE(evalJs(QStringLiteral(
            "window.codeharborFocusTerminal();"
            "window.codeharborPastePaths('ch_clip_probe %1 ',"
            "window.codeharborTerminalDiagnostics().inputGeneration) ? 'PASTED' : 'NO'").arg(i)),
            QStringLiteral("PASTED"));
        if (i < shortcuts.size()) {
            QTest::keyClick(window, Qt::Key_V, shortcuts.at(i));
        } else {
            QVERIFY(openTerminalMenu().startsWith(QStringLiteral("menu=1")));
            QCOMPARE(evalJs(QString::fromLatin1(kJsChoosePaste)), QStringLiteral("CHOSEN"));
        }
        QVERIFY2(QTest::qWaitFor([&] { return staged.size() > previousUploads; }, 5000),
                 qPrintable(QStringLiteral("clipboard gesture %1 did not upload").arg(i)));
        const auto result = staged.constLast();
        QVERIFY2(result.at(2).toString().isEmpty(), qPrintable(result.at(2).toString()));
        const QString path = result.at(1).toString();
        QVERIFY(path.endsWith(QStringLiteral("/clipboard.png")));
        QVERIFY2(QTest::qWaitFor([&] {
            return evalJs(QString::fromLatin1(kJsScreenText)).remove(u'\n').contains(path);
        }, 5000), qPrintable(evalJs(QString::fromLatin1(kJsScreenText))));
        const QString marker = QStringLiteral("CHCLIP_%1").arg(i);
        QVERIFY(!evalJs(QString::fromLatin1(kJsScreenText)).contains(marker));
        QCOMPARE(evalJs(QString::fromLatin1(kJsPressEnter)), QStringLiteral("SENT"));
        QVERIFY(waitForJs(QString::fromLatin1(kJsScreenText),
                          marker + QStringLiteral("  89 50 4e 47 0d 0a 1a 0a"), kProbeTimeoutMs));
    }

    // Leave nothing running on the fixture: the pane's own kill path, then the
    // rows it was built from.
    QVERIFY(QMetaObject::invokeMethod(m_window.get(), "paneKill"));
    QTest::qWait(1000);

    bool cleaned = false;
    std::optional<ch::RpcError> cleanupError;
    db.deleteGroup(group->id, [&](QStringList, std::optional<ch::RpcError> error) {
        cleanupError = error;
        cleaned = true;
    });
    QString cleanupFailure;
    if (!QTest::qWaitFor([&] { return cleaned; }, 15000)) {
        cleanupFailure = QStringLiteral("cleanup timed out deleting group %1")
                             .arg(group->id.value);
    } else if (cleanupError) {
        cleanupFailure = QStringLiteral("cleanup failed deleting group %1: %2")
                             .arg(group->id.value, cleanupError->message);
    }
    // `db` and `boot` are locals: the factory must not outlive them holding a
    // dangling repository.
    m_factory.setWorkspace(nullptr);
    boot.disconnectSession();
    QVERIFY2(cleanupFailure.isEmpty(), qPrintable(cleanupFailure));
}

int main(int argc, char* argv[])
{
    QStandardPaths::setTestModeEnabled(true);

    // Must precede QtWebEngineQuick::initialize(): the privileged profile the
    // pane binds carries the internal scheme (SPEC 7.2).
    ch::ViewerProfiles::registerUrlScheme();
    QtWebEngineQuick::initialize();

    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("CodeHarbor"));
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    TstTerminalPage testCase;
    return QTest::qExec(&testCase, argc, argv);
}

#include "tst_terminalpage.moc"
