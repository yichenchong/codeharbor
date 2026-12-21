// The mobile shell as the user meets it: the REAL MobileMain.qml, loaded from the
// real CodeHarbor.Mobile module, driven through the two-step walk over a fake
// codeharbord.
//
// WHY THIS EXISTS BESIDE tst_mobilenav. That gate proves the state machine:
// stages advance in order, a stale layout is discarded, exactly one pane is ever
// selected. None of that says a single page RENDERS, that the session picker's
// nested delegate model produces rows for a two-level QAbstractItemModel, or that
// PaneHostPage's kind -> page table actually resolves to a component that loads.
// Those are the failures that reach a user first, and they are invisible to a
// C++-only gate — a mistyped page name in the routing table costs nothing at
// compile time and shows a blank screen on a phone.
//
// Every case runs offscreen against an in-process transport: no SSH server, no
// display, no device. The frame grabs are written to the build tree (or to
// CH_SHELL_FRAME_DIR) so a human can look at what the assertions describe.

#include <QtTest/QtTest>

#include <QAccessible>
#include <QAbstractItemModel>
#include <QBuffer>
#include <QColor>
#include <QDesktopServices>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QEvent>
#include <QFont>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeySequence>
#include <QJSValue>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickStyle>
#include <QPointer>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QVariant>

#if CH_HAVE_QTPDF
#include <QPdfDocument>
#include <QtQml/qqml.h>
#endif

#include <algorithm>
#include <cmath>

#include "EditorFactory.h"
#include "AppSettings.h"
#include "MarkdownModel.h"
#include "MobileKeyStore.h"
#include "MobileNavFixture.h"
#include "MobileTerminalSession.h"
#include "MobileTerminalView.h"
#include "MobileViewerService.h"
#include "TerminalController.h"

using namespace ch;
using namespace chtest;

namespace {

// ssh-keygen -t ed25519 -N '' -C ch-test. A real key, because the store parses
// what it is handed before it will save it.
constexpr auto kShellPlainKey = R"(-----BEGIN OPENSSH PRIVATE KEY-----
b3BlbnNzaC1rZXktdjEAAAAABG5vbmUAAAAEbm9uZQAAAAAAAAABAAAAMwAAAAtzc2gtZW
QyNTUxOQAAACCFPLr0I6E8+7CRLJi8cjh4SciVWMEXlHzF/IIDXFBLIwAAAJDD6ACHw+gA
hwAAAAtzc2gtZWQyNTUxOQAAACCFPLr0I6E8+7CRLJi8cjh4SciVWMEXlHzF/IIDXFBLIw
AAAEB/HxJkLwbaZm48TCAx96WJuyrDUfAUyv9wZzQGfttws4U8uvQjoTz7sJEsmLxyOHhJ
yJVYwReUfMX8ggNcUEsjAAAAB2NoLXRlc3QBAgMEBQY=
-----END OPENSSH PRIVATE KEY-----
)";

// Disposable encrypted key from tst_mobilekeystore; passphrase is hunter2.
constexpr auto kShellEncryptedKey = R"(-----BEGIN OPENSSH PRIVATE KEY-----
b3BlbnNzaC1rZXktdjEAAAAACmFlczI1Ni1jdHIAAAAGYmNyeXB0AAAAGAAAABBTcp/M3c
nNn8Oi2dZiw75dAAAAGAAAAAEAAAAzAAAAC3NzaC1lZDI1NTE5AAAAIG6EvZuUuzjzQAl2
i6zHx+GGi4sIsm/e4YX+jRcSrliZAAAAkFIE5FM8xmyrcq/l69BabypTNlP65vuiNTz34Z
chBfcnKG4McfNNHZdw1TZeacl72vjmFrpAN63bN4HahCvsh+HgoDrgMHRMc39pEQT5EAAn
EqEzoQ7YsS3Tm6EYunq0XQL0Z8bTlNDGAnTWAZINad542hKZgGDVOkLtxEcWO9HhtJMzxN
oWZnUXt+al/XIEiA==
-----END OPENSSH PRIVATE KEY-----
)";

// The QML type name of an object, without the engine's instance suffix:
// "PanePickerPage_QMLTYPE_57" -> "PanePickerPage". That suffix is an engine
// implementation detail and would make every assertion here brittle.
QString qmlTypeName(QObject *object)
{
    if (!object)
        return {};
    QString name = QString::fromLatin1(object->metaObject()->className());
    const qsizetype marker = name.indexOf(QLatin1String("_QMLTYPE_"));
    if (marker >= 0)
        name.truncate(marker);
    return name;
}

// EVERYTHING here is found STRUCTURALLY — by walking the item tree and matching
// types — rather than by `id` or `objectName`. Two reasons, both load bearing:
//
//   * A compiled QML module's ids are local to the component; they are not
//     reachable from an expression evaluated outside it, so an id-based probe
//     tests nothing and reports a ReferenceError.
//   * Adding objectNames to the pages purely so a test can find them puts test
//     scaffolding into production QML. The desktop gates refuse to do that for
//     the same reason (see src/qml/tests and the comment in tst_liveshell about
//     finding the pane's view structurally), and this module follows suit.
//
// The cost is that these helpers match on Quick type names. Those are stable
// across a Qt minor, and a rename fails loudly here rather than silently passing.
template <typename Predicate>
QQuickItem *findItem(QQuickItem *item, Predicate matches)
{
    if (!item)
        return nullptr;
    if (matches(item))
        return item;
    const QList<QQuickItem *> children = item->childItems();
    for (QQuickItem *child : children) {
        if (QQuickItem *found = findItem(child, matches))
            return found;
    }
    return nullptr;
}

template <typename Predicate>
void collectItems(QQuickItem *root, const Predicate &matches, QList<QQuickItem *> &found)
{
    if (!root)
        return;
    if (matches(root))
        found.append(root);
    for (QQuickItem *child : root->childItems())
        collectItems(child, matches, found);
}

template <typename Predicate>
QList<QQuickItem *> findItems(QQuickItem *root, const Predicate &matches)
{
    QList<QQuickItem *> found;
    collectItems(root, matches, found);
    return found;
}

bool isNativeText(QQuickItem *item)
{
    // A model delegate can expose text too, but has no native text layout.
    return item->inherits("QQuickText")
        && item->property("lineCount").isValid()
        && item->property("font").isValid();
}

QQuickItem *findNativeTextShowing(QQuickItem *root, const QString &text)
{
    return findItem(root, [&text](QQuickItem *item) {
        return isNativeText(item) && item->property("text").toString() == text;
    });
}

#if CH_HAVE_QTPDF
bool isPdfPageImage(QQuickItem *item)
{
    return item->property("document").isValid()
        && item->property("currentFrame").isValid()
        && item->property("sourceSize").isValid()
        && item->property("status").isValid();
}

QQuickItem *findPdfView(QQuickItem *root)
{
    return findItem(root, [](QQuickItem *item) {
        // QML adds a generated subclass for the viewport's custom properties.
        // Native inheritance survives that suffix; exact class spelling does not.
        return item->inherits("QQuickListView")
            && item->property("zoom").isValid()
            && item->property("renderedZoom").isValid()
            && item->property("currentPage").isValid();
    });
}
#endif

bool isMarkdownInlineText(QQuickItem *item)
{
    QQuickItem *run = item->parentItem();
    return isNativeText(item) && run && run->property("modelData").isValid()
        && run->parentItem() && run->parentItem()->inherits("QQuickFlow");
}

qreal relativeLuminance(const QColor &color)
{
    const auto linear = [](qreal channel) {
        return channel <= 0.04045 ? channel / 12.92
                                 : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF())
        + 0.0722 * linear(color.blueF());
}

QRect frameRect(QQuickWindow *window, const QImage &frame, const QRectF &sceneRect)
{
    const qreal sx = qreal(frame.width()) / window->width();
    const qreal sy = qreal(frame.height()) / window->height();
    return QRectF(sceneRect.x() * sx, sceneRect.y() * sy,
                  sceneRect.width() * sx, sceneRect.height() * sy)
        .toAlignedRect().intersected(frame.rect());
}

QColor framePixel(QQuickWindow *window, const QImage &frame, const QPointF &scenePoint)
{
    return frame.pixelColor(
        std::clamp(int(scenePoint.x() * frame.width() / window->width()), 0, frame.width() - 1),
        std::clamp(int(scenePoint.y() * frame.height() / window->height()), 0, frame.height() - 1));
}

int contrastingPixels(const QImage &frame, const QRect &area, const QColor &background,
                      QColor *foreground = nullptr)
{
    const qreal backgroundLuminance = relativeLuminance(background);
    qreal strongestContrast = 1;
    int pixels = 0;
    for (int y = area.top(); y <= area.bottom(); ++y) {
        for (int x = area.left(); x <= area.right(); ++x) {
            const QColor color = frame.pixelColor(x, y);
            const qreal luminance = relativeLuminance(color);
            const qreal contrast = ((std::max)(luminance, backgroundLuminance) + 0.05)
                / ((std::min)(luminance, backgroundLuminance) + 0.05);
            if (contrast >= 4.5)
                ++pixels;
            if (foreground && contrast > strongestContrast) {
                strongestContrast = contrast;
                *foreground = color;
            }
        }
    }
    return pixels;
}

// Match either spelling of a Quick type, because which one an item has depends
// on how the active style defines it: an unstyled type is C++ ("QQuickLoader"),
// while a styled Controls type is QML-defined and arrives as
// "StackView_QMLTYPE_55_QML_63" -> "StackView". A probe that knew only one
// spelling would silently find nothing under the other style.
QQuickItem *findByType(QQuickItem *root, const QString &name)
{
    const QString cppName = QStringLiteral("QQuick") + name;
    return findItem(root, [&name, &cppName](QQuickItem *item) {
        const QString className =
            QString::fromLatin1(item->metaObject()->className());
        // "Loader" has to match QQuickLoader, and "StackView" has to match
        // StackView_QMLTYPE_55_QML_63, so both spellings are tried for one name.
        return className == cppName || className == name
               || qmlTypeName(item) == name;
    });
}

// The page the StackView is showing. Found by walking to the StackView and
// reading its currentItem property, which IS public API — unlike its id.
QQuickItem *currentPage(QQuickWindow *window)
{
    QQuickItem *stack = findByType(window->contentItem(), QStringLiteral("StackView"));
    if (!stack)
        return nullptr;
    return stack->property("currentItem").value<QQuickItem *>();
}

int stackDepth(QQuickWindow *window)
{
    QQuickItem *stack = findByType(window->contentItem(), QStringLiteral("StackView"));
    return stack ? stack->property("depth").toInt() : -1;
}

// How many rows a page's list is actually showing.
int listCount(QQuickItem *page)
{
    QQuickItem *view = findByType(page, QStringLiteral("ListView"));
    return view ? view->property("count").toInt() : -1;
}

// Captures what the pane WRITES to its PTY, and nothing else.
//
// tst_mobileterminal and tst_terminalcontroller each carry a full FakeChannel
// with a read side; this test needs no read side at all, because remote output
// is injected straight through TerminalController::ingestOutput(). So this is
// deliberately not a third copy of that class - it is the smaller thing the
// question here needs. NOT a QBuffer, for the same reason those two say: a
// QBuffer makes written bytes readable, so every report this test sends would
// come back as terminal output.
class CapturingPty : public QIODevice {
public:
    CapturingPty() { open(QIODevice::ReadWrite | QIODevice::Unbuffered); }

    bool isSequential() const override { return true; }
    const QByteArray &written() const { return m_written; }
    void clearWritten() { m_written.clear(); }

protected:
    qint64 readData(char *, qint64) override { return 0; }
    qint64 writeData(const char *data, qint64 maxSize) override
    {
        m_written.append(data, maxSize);
        return maxSize;
    }

private:
    QByteArray m_written;
};

// The pane host's single Loader, and what it has loaded.
QQuickItem *findByQmlTypeIn(QQuickItem *root, const QString &typeName)
{
    return findItem(root, [&typeName](QQuickItem *item) {
        return qmlTypeName(item) == typeName;
    });
}

QQuickItem *paneLoaderOf(QQuickItem *host)
{
    return findByType(host, QStringLiteral("Loader"));
}

// The first item anywhere under `root` whose `text` property reads exactly
// `text`. Structural, like everything else here: it is how a case checks what
// the header is SHOWING rather than which property it happens to be bound to.
QQuickItem *findItemShowing(QQuickItem *root, const QString &text)
{
    return findItem(root, [&text](QQuickItem *candidate) {
        const QVariant value = candidate->property("text");
        return value.isValid() && value.toString() == text;
    });
}

// The KeyImportSheet ConnectPage HOSTS, found by type rather than by id.
//
// A standalone instance would be a sheet nobody uses: ConnectPage is what hands
// the sheet its safe-area insets and its keyStoreRef, so a bare one is wired to
// nothing. It is a Popup, so it is not in the item tree - hence findChildren on
// the QObject tree rather than findItem.
QObject *hostedKeySheet(QQuickItem *connectPage)
{
    for (QObject *child : connectPage->findChildren<QObject *>()) {
        if (child->inherits("QQuickPopup")
            && QString::fromLatin1(child->metaObject()->className())
                   .contains(QStringLiteral("KeyImportSheet"))) {
            return child;
        }
    }
    return nullptr;
}

// Every key sequence a QML Shortcut is really bound to, expanded exactly as
// QQuickShortcut expands it: a string is parsed as a sequence, and an integer is
// a QKeySequence::StandardKey standing for EVERY platform binding of that
// standard key. The expansion is the point — StandardKey.Back silently includes
// Backspace on Windows, and a test that only compared the written spelling would
// never see it.
QList<QKeySequence> boundSequences(const QObject *shortcut)
{
    QList<QKeySequence> bound;
    const QVariantList values = shortcut->property("sequences").toList();
    for (const QVariant &value : values) {
        if (value.typeId() == QMetaType::Int) {
            bound += QKeySequence::keyBindings(
                static_cast<QKeySequence::StandardKey>(value.toInt()));
        } else {
            bound += QKeySequence::fromString(value.toString());
        }
    }
    return bound;
}

// Every live item of a QML type under `item`: the single-live-pane invariant is
// measured in objects that exist, not in a property that claims one.
int countItemsOfType(QQuickItem *item, const QString &typeName)
{
    if (!item)
        return 0;
    int found = qmlTypeName(item) == typeName ? 1 : 0;
    const QList<QQuickItem *> children = item->childItems();
    for (QQuickItem *child : children)
        found += countItemsOfType(child, typeName);
    return found;
}

// ---- driving the fake codeharbord for a single viewer page ------------------
//
// The page cases below answer RPCs in the middle of a gesture, which is the only
// way to test what a page does with a reply that lands late, or never. These are
// the four reply shapes those pages consume; each mirrors the one the daemon
// really sends (see remote/src/files.ts and src/mobile/tests/tst_mobileviewers.cpp,
// which pins the same shapes against the service itself).

// The subset of `requests` with one method. A single gesture issues more than one
// call — a listing and the SPEC 9 resolve go out together — so a case picks the
// one it means instead of assuming an order.
QVector<QJsonObject> requestsFor(const QVector<QJsonObject> &requests,
                                 const char *method)
{
    QVector<QJsonObject> matching;
    for (const QJsonObject &request : requests) {
        if (request.value(QStringLiteral("method")).toString()
            == QLatin1String(method)) {
            matching.push_back(request);
        }
    }
    return matching;
}

int requestId(const QJsonObject &request)
{
    return request.value(QStringLiteral("id")).toInt();
}

QString requestPath(const QJsonObject &request)
{
    return request.value(QStringLiteral("params"))
        .toObject()
        .value(QStringLiteral("path"))
        .toString();
}

QByteArray listingFrame(int id, const QStringList &directories,
                        const QStringList &files)
{
    QJsonArray entries;
    for (const QString &name : directories)
        entries.append(QJsonObject{{"name", name}, {"kind", "directory"}});
    for (const QString &name : files)
        entries.append(QJsonObject{{"name", name}, {"kind", "file"}});
    return resultFrame(id, QJsonObject{{"entries", entries}});
}

QByteArray textReadFrame(int id, const QString &text, const QString &revision)
{
    return resultFrame(id, QJsonObject{{"encoding", "utf-8"},
                                       {"content", text},
                                       {"revision", revision},
                                       {"truncated", false}});
}

// A base64 reply, which is what the daemon sends for bytes its strict UTF-8
// decoder refused — an image or a PDF, in these cases.
QByteArray byteReadFrame(int id, const QByteArray &bytes)
{
    return resultFrame(id,
                       QJsonObject{{"encoding", "base64"},
                                   {"content",
                                    QString::fromLatin1(bytes.toBase64())},
                                   {"revision", "r1"},
                                   {"truncated", false}});
}

QByteArray resolveFrame(int id, const QString &path, bool insideRepositoryRoot)
{
    return resultFrame(id, QJsonObject{{"path", path},
                                       {"insideRepositoryRoot",
                                        insideRepositoryRoot}});
}

// A real PNG, so the image handshake is exercised against bytes a decoder
// accepts rather than a placeholder.
QByteArray pngBytes()
{
    QImage image(4, 4, QImage::Format_RGB32);
    image.fill(Qt::red);
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return buffer.data();
}

#if CH_HAVE_QTPDF
QByteArray linkedPdfBytes(int firstPageHeight = 400)
{
    // The left half of page one is a URI annotation; the right half links to
    // page two. Explicit xref offsets make this a complete, decodable PDF.
    const QByteArray textStream(
        "1 0 0 rg 0 0 300 400 re f\n"
        "0 0 0 rg BT /F1 20 Tf 20 320 Td (Selectable text) Tj ET\n");
    const QList<QByteArray> objects{
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 "
            + QByteArray::number(firstPageHeight)
            + "] /Resources << /Font << /F1 9 0 R >> >> /Contents 4 0 R /Annots [7 0 R 8 0 R] >>",
        "<< /Length " + QByteArray::number(textStream.size()) + " >>\nstream\n"
            + textStream + "endstream",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 400] /Contents 6 0 R >>",
        "<< /Length 25 >>\nstream\n0 0 1 rg 0 0 300 400 re f\nendstream",
        "<< /Type /Annot /Subtype /Link /Rect [0 0 150 400] "
        "/A << /S /URI /URI (ch-pdf-test://must-not-leave/) >> >>",
        "<< /Type /Annot /Subtype /Link /Rect [150 0 300 400] /Dest [5 0 R /Fit] >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    };
    QByteArray pdf("%PDF-1.4\n");
    QList<qsizetype> offsets{0};
    for (qsizetype i = 0; i < objects.size(); ++i) {
        offsets.append(pdf.size());
        pdf += QByteArray::number(i + 1) + " 0 obj\n" + objects.at(i) + "\nendobj\n";
    }
    const qsizetype xref = pdf.size();
    pdf += "xref\n0 " + QByteArray::number(offsets.size()) + "\n0000000000 65535 f \n";
    for (qsizetype i = 1; i < offsets.size(); ++i)
        pdf += QByteArray::number(offsets.at(i)).rightJustified(10, '0') + " 00000 n \n";
    pdf += "trailer\n<< /Size " + QByteArray::number(offsets.size())
           + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    return pdf;
}

QByteArray widePdfBytes(int pageCount)
{
    QByteArray kids;
    for (int page = 0; page < pageCount; ++page)
        kids += QByteArray::number(page + 3) + " 0 R ";
    QList<QByteArray> objects{
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [" + kids + "] /Count "
            + QByteArray::number(pageCount) + " >>",
    };
    for (int page = 0; page < pageCount; ++page)
        objects.append("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 14400 1] >>");
    QByteArray pdf("%PDF-1.4\n");
    QList<qsizetype> offsets{0};
    for (qsizetype object = 0; object < objects.size(); ++object) {
        offsets.append(pdf.size());
        pdf += QByteArray::number(object + 1) + " 0 obj\n"
            + objects.at(object) + "\nendobj\n";
    }
    const qsizetype xref = pdf.size();
    pdf += "xref\n0 " + QByteArray::number(offsets.size()) + "\n0000000000 65535 f \n";
    for (qsizetype object = 1; object < offsets.size(); ++object)
        pdf += QByteArray::number(offsets.at(object)).rightJustified(10, '0')
            + " 00000 n \n";
    pdf += "trailer\n<< /Size " + QByteArray::number(offsets.size())
        + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    return pdf;
}

QByteArray transparentPaperPdfBytes(int pageHeight)
{
    // Default black text only: no page-fill command and no painted white box.
    const QByteArray stream = "BT /F1 12 Tf 20 "
        + QByteArray::number(pageHeight - 16) + " Td (Readable PDF) Tj ET\n";
    const QList<QByteArray> objects{
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 "
            + QByteArray::number(pageHeight)
            + "] /Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>",
        "<< /Length " + QByteArray::number(stream.size()) + " >>\nstream\n"
            + stream + "endstream",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    };
    QByteArray pdf("%PDF-1.4\n");
    QList<qsizetype> offsets{0};
    for (qsizetype i = 0; i < objects.size(); ++i) {
        offsets.append(pdf.size());
        pdf += QByteArray::number(i + 1) + " 0 obj\n" + objects.at(i) + "\nendobj\n";
    }
    const qsizetype xref = pdf.size();
    pdf += "xref\n0 " + QByteArray::number(offsets.size()) + "\n0000000000 65535 f \n";
    for (qsizetype i = 1; i < offsets.size(); ++i)
        pdf += QByteArray::number(offsets.at(i)).rightJustified(10, '0') + " 00000 n \n";
    pdf += "trailer\n<< /Size " + QByteArray::number(offsets.size())
        + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    return pdf;
}
#endif

// The first descendant QObject (not only Items — an ch::EditorController is
// parented to the page but is not one) whose C++ class is `className`.
QObject *findObjectOfClass(QObject *root, const QString &className)
{
    if (!root)
        return nullptr;
    const QList<QObject *> children = root->findChildren<QObject *>();
    for (QObject *child : children) {
        if (QString::fromLatin1(child->metaObject()->className()) == className)
            return child;
    }
    return nullptr;
}

// Call a function declared on a QML object. QML function parameters arrive as
// QVariant whatever their declared type, which is why every argument here is
// wrapped in one.
bool callQmlFunction(QObject *object, const char *name,
                     const QVariant &argument = QVariant())
{
    if (!object)
        return false;
    if (!argument.isValid())
        return QMetaObject::invokeMethod(object, name);
    return QMetaObject::invokeMethod(object, name, Q_ARG(QVariant, argument));
}

// Answer an editor page's first read, leaving a clean buffer holding `content`,
// and hand back the REAL ch::EditorController the page minted. The editor cases
// drive that object rather than a stand-in: the page's whole job is to react
// correctly to its contract, and a double could be made to agree with a wrong
// page.
QObject *openEditor(QQuickItem *page, const QString &content,
                    const QString &revision,
                    const QVector<QJsonObject> &requests,
                    FakeTransport &transport)
{
    const QVector<QJsonObject> reads =
        requestsFor(requests, ch::rpc::kMethodReadFile);
    if (reads.size() != 1)
        return nullptr;
    transport.deliver(textReadFrame(requestId(reads.at(0)), content, revision));
    return findObjectOfClass(page, QStringLiteral("ch::EditorController"));
}

}  // namespace

class PdfUrlRecorder : public QObject {
    Q_OBJECT
public:
    QList<QUrl> urls;
public slots:
    void record(const QUrl &url) { urls.append(url); }
};

class ConnectionAttemptState : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString connectionState READ state NOTIFY connectionStateChanged)
    Q_PROPERTY(QString statusText READ statusText CONSTANT)
public:
    QString state() const { return m_state; }
    QString statusText() const { return {}; }
    void setState(const QString &state)
    {
        m_state = state;
        emit connectionStateChanged();
    }
    QList<QVariantMap> credentialReplies;
    QList<bool> trustReplies;
    Q_INVOKABLE void submitCredential(QString secret, QString kind)
    {
        credentialReplies.append({{QStringLiteral("secret"), secret},
                                  {QStringLiteral("kind"), kind}});
    }
    Q_INVOKABLE void acceptHostKey(bool trusted) { trustReplies.append(trusted); }
    Q_INVOKABLE QString connectToServer(QVariantMap profile)
    {
        emit connectionRequested(profile);
        return QStringLiteral("test-profile");
    }
signals:
    void connectionStateChanged();
    void credentialPrompt(QString user, QString host, QString prompt, QString kind);
    void hostKeyPrompt(QString host, QString fingerprint, QString keyType);
    void connectionRequested(QVariantMap profile);
private:
    QString m_state = QStringLiteral("disconnected");
};

class TstMobileShell : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();

    void theFirstScreenIsTheConnectPage();
    void aBlankNodePathBlocksConnecting();
    void aDragOverTheTerminalSendsWheelReports();
    void theKeySheetFitsTheScreenAndScrolls();
    void theKeySheetOffersSavingOnDeviceOnlyAsASeparateTap();
    void aSavedKeyRowsDeleteButtonIsReachableAndErasesTheFile();
    void theSaveOfferIsScrolledOnScreenAfterAPasteImport();
    void editingThePasteBoxKeepsTheCursorInView();
    void theSessionPickerListsEverySessionTheServerReported();
    void thePanePickerListsBothRegionsOfTheSelectedSession();
    void aTerminalLeafLoadsTheTerminalPage();
    void aMarkdownLeafLoadsTheMarkdownPage();
    void paneNavigationPreservesReservedFilenameCharacters();
    void aWebLeafKeepsItsAddressAndClosesBackToThePicker();
    void anUnknownKindLandsOnTheUnsupportedPage();
    void onlyOnePaneIsEverLoaded();
    void backFromThePaneUnloadsIt();
    void theUnsupportedPageIsToldWhichKindItCouldNotShow();
    void thePaneHeaderFollowsTheLoadedPageAndResetsWithThePane();
    void disconnectingFromAPaneCollapsesTheStackInOneStep();
    void theBackGestureIsNotBoundToAnyTypingKey();
    void theErrorStripComesBackForTheNextMessage();

    // ---- one viewer page at a time (requested by the viewer-page slice) ----
    void tappingASecondFileRetargetsTheLoadedViewer();
    void openingMarkdownFromTheDirectoryUsesOneCurrentRootRead();
    void theSessionRootListsEvenWithoutATrailingSlash();
    void tappingADirectoryListsItExactlyOnceAndRenamesTheHeader();
    void anEmptyDirectorySaysSoOnlyOnceItHasAnswered();
    void leavingADirtyBufferAsksFirstAndKeepsNamingTheOpenFile();
    void aLoadLandingOnADirtyBufferKeepsTheEditsAndFlagsAConflict();
    void anEditMadeWhileASaveIsInFlightStaysUnsaved();
    void theFirstKeystrokeIsReportedWithoutWaitingForTheDebounce();
    void aCrlfFileIsSplitWithoutCarriageReturns();
    void anOrderedListItemIsNotDrawnAsABullet();
    void markdownTextPreservesLinesAndWrapsLongTokens();
    void markdownImageAliasesShareCompletion_data();
    void markdownImageAliasesShareCompletion();
    void markdownImagesRequireAKnownProjectRoot();
    void markdownImageContainmentAnswersMatchTheProjectRoot_data();
    void markdownImageContainmentAnswersMatchTheProjectRoot();
    void retargetingTheImagePaneHandsBackTheBytes();
    // Declared unconditionally and SKIPPED inside when the optional Qt module is
    // absent, rather than compiled out: a slot behind a preprocessor conditional
    // has to be seen the same way by moc and by the compiler, and a build where
    // those two disagree fails at link time with nothing pointing at the cause.
    void thePdfSpoolFileIsDeletedWhenThePaneMovesOnAndWhenItDies();
    void pdfLinksNeverLeaveTheAppButInternalNavigationAndZoomWork();
    void pdfNativeDocumentClosesBeforeSpoolReleaseAndReopensTheSameSource();
    void pdfDecodersWaitForPositiveViewportGeometry();
    void pdfServiceRetirementClosesAllNativeDocumentsBeforeRemovingSpools_data();
    void pdfServiceRetirementClosesAllNativeDocumentsBeforeRemovingSpools();
    void pdfTransparentPagesPaintWhitePaperWithReadableInk_data();
    void pdfTransparentPagesPaintWhitePaperWithReadableInk();
    void nativeControlsRemainReadableAcrossLiveThemeChanges();
    void aWebPageWithoutNativePolicyRefusesToLoadAndExplainsWhy();
    void revisitingATextPathDoesNotAcceptItsPreviousRead();
    void pdfRastersStayBoundedForTallPagesAtMaximumZoom();
    void markdownImagePrototypeNamesResolveAndLoad_data();
    void markdownImagePrototypeNamesResolveAndLoad();
    void markdownLinksAndImagesExposeWorkingAccessibility();
    void markdownRefusalReasonsUpdateTheVisibleAltText();
    void nestedMarkdownQuotesRetainTheirIndentation();
    void deepMarkdownIndentationKeepsTextReadable_data();
    void deepMarkdownIndentationKeepsTextReadable();
    void completedConnectionAttemptsForgetUnusedPassphrases_data();
    void completedConnectionAttemptsForgetUnusedPassphrases();
    void queuedEditorSavesKeepNewerEditsUnsaved();
    void aCleanQueuedEditorSaveAllowsLaterExternalReload();
    void settledAttemptsClosePromptDialogsAndRetireTheirResponses_data();
    void settledAttemptsClosePromptDialogsAndRetireTheirResponses();
    void connectingWhilePassphraseIsFocusedTransfersItBeforeDialing();
    void lateRecoveryScopeKeepsEditsAndSeparatesSnapshotTargets();
    void recoveryOffersRetireWhenTheirScopeOrDocumentChanges_data();
    void recoveryOffersRetireWhenTheirScopeOrDocumentChanges();
    void replacingAPaneRetiresResourceOwnershipBeforeDeferredDeletion_data();
    void replacingAPaneRetiresResourceOwnershipBeforeDeferredDeletion();
    void replacingMarkdownRetiresImageOwnershipBeforeDeferredDeletion_data();
    void replacingMarkdownRetiresImageOwnershipBeforeDeferredDeletion();
    void pdfWidePagesKeepTheLiveDelegateCountBounded();
    void markdownLargeBlocksKeepNativeItemCountsBounded_data();
    void markdownLargeBlocksKeepNativeItemCountsBounded();
    void retargetingMarkdownRetiresItsOfferedLink();
    void leavingADirtyEditorThroughEveryBackRouteRequiresDiscard_data();
    void leavingADirtyEditorThroughEveryBackRouteRequiresDiscard();

private:
    // One engine per case: the shell keeps per-session state, and a case that
    // inherited another's stack would be asserting on somebody else's walk.
    struct Shell {
        Fixture fixture;
        MobileViewerService viewers{&fixture.client, nullptr};
        QQmlApplicationEngine engine;

        Shell()
        {
            // No type registration here on purpose: ch_mobile's own QML module
            // (CodeHarbor.Mobile.Core) registers every C++ type QML names
            // statically, so this host loads exactly the module a device loads.
            // That is the point — a gate that hand-registered types would be
            // proving a configuration no real host uses.

            engine.rootContext()->setContextProperty(QStringLiteral("mobile"),
                                                     &fixture.mobile);
            engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                     &fixture.controller);
            engine.rootContext()->setContextProperty(QStringLiteral("layouts"),
                                                     &fixture.layouts);
            engine.rootContext()->setContextProperty(
                QStringLiteral("viewerService"), &viewers);
            // terminalFactory, keyStore and editorFactory are deliberately NOT
            // installed. Every page guards its context properties the way the
            // desktop module does, so their absence exercises the degraded path
            // — chrome without a live backend — which is what a page must do
            // rather than throwing a ReferenceError that aborts the binding pass
            // building the whole pane.
            engine.loadFromModule(QStringLiteral("CodeHarbor.Mobile"),
                                  QStringLiteral("MobileMain"));
        }

        QQuickWindow *window() const
        {
            if (engine.rootObjects().isEmpty())
                return nullptr;
            return qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        }
    };

    // ONE viewer page, alone in a phone-shaped window, over the same fake
    // codeharbord the shell walk uses.
    //
    // In production these pages are built by PaneHostPage's Loader, which hands
    // them exactly the properties `properties` spells out here; instantiating one
    // directly is that, minus the shell. It is what lets a case answer an RPC in
    // the middle of a gesture, and what lets the editor cases drive a REAL
    // ch::EditorController rather than a stand-in that could happily agree with a
    // wrong page.
    //
    // A real window, shown offscreen, because a ListView with no size creates no
    // delegates at all — and several of these cases assert on what a row shows.
    struct PageHost {
        Fixture fixture;
        MobileViewerService viewers{&fixture.client, nullptr};
        EditorFactory editors{&fixture.client};
        QQmlApplicationEngine engine;
        QScopedPointer<QObject> root;

        PageHost(const QString &type, const QString &properties)
        {
            engine.rootContext()->setContextProperty(QStringLiteral("mobile"),
                                                     &fixture.mobile);
            engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                     &fixture.controller);
            engine.rootContext()->setContextProperty(QStringLiteral("layouts"),
                                                     &fixture.layouts);
            engine.rootContext()->setContextProperty(
                QStringLiteral("viewerService"), &viewers);
            engine.rootContext()->setContextProperty(
                QStringLiteral("editorFactory"), &editors);
            engine.addImageProvider(MobileImageProvider::providerId(),
                                    viewers.createImageProvider());

            const QString source =
                QStringLiteral("import QtQuick\n"
                               "import QtQuick.Window\n"
                               "import CodeHarbor.Mobile\n"
                               "Window {\n"
                               "    width: 412\n"
                               "    height: 892\n"
                               "    visible: true\n"
                               "    %1 {\n"
                               "        anchors.fill: parent\n"
                               "        %2\n"
                               "    }\n"
                               "}\n")
                    .arg(type, properties);
            QQmlComponent component(&engine);
            component.setData(source.toUtf8(),
                              QUrl(QStringLiteral("qrc:/tst_mobileshell/page.qml")));
            if (component.isError())
                qWarning("%s", qPrintable(component.errorString()));
            root.reset(component.create());
        }

        QQuickWindow *window() const
        {
            return qobject_cast<QQuickWindow *>(root.data());
        }

        // The page under test: the window's one declared child.
        QQuickItem *page() const
        {
            QQuickWindow *w = window();
            if (!w || w->contentItem()->childItems().isEmpty())
                return nullptr;
            return w->contentItem()->childItems().first();
        }

        // Everything the page has asked the server since the last call.
        QVector<QJsonObject> requests() { return takeRequests(fixture.transport); }

        void deliver(const QByteArray &frame) { fixture.transport.deliver(frame); }
    };

    // Bring a page up and wait for its window, so its views have a size.
    bool showPage(PageHost &host);

    // Save a frame of the shell as it stands. Visual evidence for the assertion
    // beside it, and the only way a reviewer can see that "the pane picker lists
    // two rows" means a legible list rather than two overlapping zero-height
    // delegates.
    void grabFrame(Shell &shell, const QString &name);

    QString m_frameDir;
};

void TstMobileShell::initTestCase()
{
    // The shell writes through the REAL UiStateStore (per-user QSettings), as
    // main.cpp leaves it. Redirect at the process level rather than into the
    // developer's own config, exactly as src/app/tests does.
    QStandardPaths::setTestModeEnabled(true);

    m_frameDir = qEnvironmentVariable("CH_SHELL_FRAME_DIR");
    if (m_frameDir.isEmpty())
        m_frameDir = QDir::current().filePath(QStringLiteral("shell-frames"));
    QDir().mkpath(m_frameDir);
    qInfo("shell frames: %s", qPrintable(m_frameDir));
}

bool TstMobileShell::showPage(PageHost &host)
{
    QQuickWindow *window = host.window();
    if (!window)
        return false;
    window->show();
    return QTest::qWaitForWindowExposed(window) && host.page() != nullptr;
}

void TstMobileShell::grabFrame(Shell &shell, const QString &name)
{
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    // A phone-shaped surface, so the frames show what the layout does at the
    // aspect ratio it was designed for rather than at a desktop default.
    window->resize(412, 892);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    // Wait out the StackView push transition before grabbing. currentItem
    // changes the instant the stage does, but the OUTGOING page is still on
    // screen until the transition finishes — so an immediate grab produces a
    // frame of the previous page beside an assertion about the current one,
    // which is worse than no evidence at all.
    QQuickItem *stack = findByType(window->contentItem(), QStringLiteral("StackView"));
    QVERIFY(stack);
    QTRY_VERIFY(!stack->property("busy").toBool());
    // One more turn of the loop so the settled scene graph is what gets grabbed.
    QTest::qWait(50);

    const QImage frame = window->grabWindow();
    QVERIFY(!frame.isNull());
    // A blank grab is the failure this catches: a shell that loaded, bound and
    // reported no errors while drawing nothing at all.
    QVERIFY(frame.width() > 0 && frame.height() > 0);
    const QString path = QDir(m_frameDir).filePath(name + QStringLiteral(".png"));
    QVERIFY2(frame.save(path), qPrintable(path));
}

void TstMobileShell::nativeControlsRemainReadableAcrossLiveThemeChanges()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    AppSettings *settings = shell.fixture.controller.settings();
    QVERIFY(settings);
    const QString originalTheme = settings->theme();
    const auto restoreTheme = qScopeGuard([settings, originalTheme] {
        settings->setTheme(originalTheme);
    });

    // These are real Material controls underneath the REAL MobileMain window.
    // No attached theme/foreground binding is repeated by the fixture. A flat
    // toolbar button and an unfilled text field expose native ink on the custom
    // panel, matching the integration boundary that lost readability.
    QQmlComponent component(&shell.engine);
    component.setData(QByteArrayLiteral(
        "import QtQuick\n"
        "import QtQuick.Controls\n"
        "import CodeHarbor.Mobile\n"
        "Rectangle {\n"
        " width: 360; height: 190; z: 10000; color: MobileTheme.surfaceRaised\n"
        " Column { x: 24; y: 24; spacing: 12\n"
        "  Button { width: 280; height: 56; text: \"MMMMMMMM\"; flat: true\n"
        "           hoverEnabled: false; font.pixelSize: 24 }\n"
        "  TextField { width: 280; height: 52; text: \"MMMMMMMM\"; readOnly: true\n"
        "              background: null; hoverEnabled: false; cursorVisible: false\n"
        "              leftPadding: 0; rightPadding: 0; font.pixelSize: 24 }\n"
        " }\n"
        "}\n"), QUrl(QStringLiteral("qrc:/tst_mobileshell/native-theme-consumers.qml")));
    QVERIFY2(!component.isError(), qPrintable(component.errorString()));
    QScopedPointer<QObject> overlay(component.create(shell.engine.rootContext()));
    auto *panel = qobject_cast<QQuickItem *>(overlay.data());
    QVERIFY2(panel, qPrintable(component.errorString()));
    panel->setParent(window->contentItem());
    panel->setParentItem(window->contentItem());
    QQuickItem *button = findItem(panel, [](QQuickItem *item) {
        return item->inherits("QQuickButton");
    });
    QQuickItem *field = findItem(panel, [](QQuickItem *item) {
        return item->inherits("QQuickTextInput");
    });
    QVERIFY(button);
    QVERIFY(field);
    QQuickItem *buttonLabel = button->property("contentItem").value<QQuickItem *>();
    QVERIFY(buttonLabel);
    QList<QColor> panelColors;
    QList<QColor> buttonColors;
    QList<QColor> fieldColors;
    for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("light"),
                                 QStringLiteral("dark")}) {
        settings->setTheme(theme);
        QColor panelColor;
        QColor buttonInk;
        QColor fieldInk;
        const auto readableFrame = [&] {
            const QImage frame = window->grabWindow();
            if (frame.isNull())
                return false;
            panelColor = framePixel(window, frame, panel->mapToScene(QPointF(8, 8)));
            const QRect buttonArea = frameRect(window, frame,
                buttonLabel->mapRectToScene(buttonLabel->boundingRect()));
            const qreal textWidth = (std::min)(field->width(),
                                             field->property("contentWidth").toReal());
            const QRect fieldArea = frameRect(window, frame,
                field->mapRectToScene(QRectF(field->property("leftPadding").toReal(),
                                            0, textWidth, field->height())));
            if (contrastingPixels(frame, buttonArea, panelColor, &buttonInk) < 20
                || contrastingPixels(frame, fieldArea, panelColor, &fieldInk) < 20)
                return false;
            const qreal background = relativeLuminance(panelColor);
            return theme == QLatin1String("dark")
                ? relativeLuminance(buttonInk) > background
                    && relativeLuminance(fieldInk) > background
                : relativeLuminance(buttonInk) < background
                    && relativeLuminance(fieldInk) < background;
        };
        QTRY_VERIFY(readableFrame()); // >= 4.5:1 against actually painted pixels.
        panelColors.append(panelColor);
        buttonColors.append(buttonInk);
        fieldColors.append(fieldInk);
    }
    QVERIFY(relativeLuminance(panelColors.at(1)) > relativeLuminance(panelColors.at(0)));
    QVERIFY(relativeLuminance(buttonColors.at(1)) < relativeLuminance(buttonColors.at(0)));
    QVERIFY(relativeLuminance(fieldColors.at(1)) < relativeLuminance(fieldColors.at(0)));
    QCOMPARE(panelColors.at(2), panelColors.at(0));
}

void TstMobileShell::theFirstScreenIsTheConnectPage()
{
    // Nothing about this client works before a server is reachable, so the
    // Servers stage must land on the page that gets one — and it must load
    // without the connect slice's optional context properties present.
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY2(window, "MobileMain.qml did not produce a window");

    QCOMPARE(stackDepth(window), 1);
    QCOMPARE(qmlTypeName(currentPage(window)), QStringLiteral("ConnectPage"));
    grabFrame(shell, QStringLiteral("01-connect"));
}

// A blank remote Node path used to sail through this form and fail on the
// server, one SSH handshake later, with a prerequisite report about the remote
// instead of about the field the user left empty. README documents the value as
// an absolute path and states it is deliberately NOT looked up on `PATH`, so
// blank is not a sanctioned shortcut and the form is where it must be caught.
void TstMobileShell::aBlankNodePathBlocksConnecting()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY2(window, "MobileMain.qml did not produce a window");

    QQuickItem *page = currentPage(window);
    QCOMPARE(qmlTypeName(page), QStringLiteral("ConnectPage"));

    // A host and user alone are NOT enough any more.
    page->setProperty("hostText", QStringLiteral("box.local"));
    page->setProperty("userText", QStringLiteral("someone"));
    page->setProperty("nodePathText", QString());
    QVERIFY2(!page->property("formValid").toBool(),
             "a blank node path still counted as a valid form");

    // And the reason names the field AND the command that answers it, so
    // "required" does not just relocate the guesswork.
    const QString blankMessage = page->property("validationMessage").toString();
    QVERIFY2(blankMessage.contains(QStringLiteral("Node path")),
             qPrintable(blankMessage));
    QVERIFY2(blankMessage.contains(QStringLiteral("command -v node")),
             qPrintable(blankMessage));
    // The host the user already typed is spliced in, not a placeholder.
    QVERIFY2(blankMessage.contains(QStringLiteral("ssh box.local")),
             qPrintable(blankMessage));

    // Whitespace is not a value.
    page->setProperty("nodePathText", QStringLiteral("   "));
    QVERIFY2(!page->property("formValid").toBool(),
             "whitespace counted as a node path");

    // A real path completes the form.
    page->setProperty("nodePathText", QStringLiteral("/usr/bin/node"));
    QVERIFY2(page->property("formValid").toBool(),
             "a complete form was still rejected");
    QCOMPARE(page->property("validationMessage").toString(), QString());
}

void TstMobileShell::theSessionPickerListsEverySessionTheServerReported()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);

    shell.fixture.listSessions({QStringLiteral("s1"), QStringLiteral("s2")});
    // Step one of the walk. The stage is what drives the stack, so this is the
    // shell reacting to the controller rather than the test pushing a page.
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    QCOMPARE(qmlTypeName(currentPage(window)),
             QStringLiteral("SessionPickerPage"));

    // The sidebar model is a TWO-LEVEL QAbstractItemModel: groups at the root,
    // Dev Sessions as their children. The page's outer ListView therefore counts
    // GROUPS, and the sessions come from a nested DelegateModel rooted at the
    // group's index — the same construction src/qml/SessionsSidebar.qml uses,
    // because a flattening proxy would be a second, mobile-only view of the
    // workspace tree that could disagree with the desktop about ordering.
    //
    // So: one group row, and the model really does hold the two sessions under
    // it. That the nested level RENDERS is what the frame grab below shows.
    QQuickItem *page = currentPage(window);
    QCOMPARE(listCount(page), 1);
    const QAbstractItemModel *sessions = shell.fixture.controller.sessionsModel();
    QCOMPARE(sessions->rowCount(), 1);
    QCOMPARE(sessions->rowCount(sessions->index(0, 0)), 2);
    grabFrame(shell, QStringLiteral("02-sessions"));
}

void TstMobileShell::thePanePickerListsBothRegionsOfTheSelectedSession()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);

    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));

    // Step two: both server-authoritative region trees, flattened into one list.
    QCOMPARE(qmlTypeName(currentPage(window)), QStringLiteral("PanePickerPage"));
    QQuickItem *page = currentPage(window);
    QCOMPARE(listCount(page), 2);
    grabFrame(shell, QStringLiteral("03-panes"));
}

void TstMobileShell::aTerminalLeafLoadsTheTerminalPage()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));

    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));
    QQuickItem *page = currentPage(window);
    QCOMPARE(qmlTypeName(page), QStringLiteral("PaneHostPage"));

    // The routing table resolved to a component that actually loaded. The
    // Loader's STATUS is the assertion, not the source string alone: a
    // misspelled page name leaves the source set and the status in Error, so a
    // source-only check would pass on a pane that shows the user nothing.
    QQuickItem *loader = paneLoaderOf(page);
    QVERIFY(loader);
    QCOMPARE(loader->property("status").toInt(), 1);  // Loader.Ready
    QVERIFY(loader->property("source").toUrl().toString()
                .endsWith(QStringLiteral("TerminalPage.qml")));
    QCOMPARE(countItemsOfType(page, QStringLiteral("TerminalPage")), 1);

    // A page that LOADED is not a page that WORKS. The terminal only exists once
    // MobileAppController::createTerminalSession() has handed it a live
    // ch::MobileTerminalSession, and that call returns a C++ type: if the type is
    // not registered with QML the call fails at runtime ("Unknown method return
    // type"), the Loader still reports Ready, and the user gets a terminal pane
    // that can never attach to anything. So the session itself is the assertion.
    QQuickItem *terminal = findByQmlTypeIn(page, QStringLiteral("TerminalPage"));
    QVERIFY(terminal);
    QObject *session = terminal->property("session").value<QObject *>();
    QVERIFY2(session, "TerminalPage loaded without a MobileTerminalSession");
    QCOMPARE(QString::fromLatin1(session->metaObject()->className()),
             QStringLiteral("ch::MobileTerminalSession"));
    // And it is wired to a screen, which is what the renderer draws from.
    QVERIFY(session->property("screen").value<QObject *>());
    grabFrame(shell, QStringLiteral("04-terminal-pane"));
}

// The QML half of the tmux scroll fix, driven through the real MouseArea.
//
// tst_mobileterminal asserts the BYTES for a given notch count by calling
// sendMouseWheel() directly. That leaves the part the user actually touches
// unproven: the travel-to-notch arithmetic, the swipe direction, and the
// pixel-to-cell conversion could each be wrong and that test would still pass.
// So this one synthesises a drag on the page and reads what reached the PTY.
void TstMobileShell::aDragOverTheTerminalSendsWheelReports()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));
    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));

    // Let the StackView push FINISH before touching anything. Mid-transition the
    // page is still sliding horizontally, so a synthesised press lands at a
    // different cell than the arithmetic here predicts, and the item moving
    // under a stationary finger generates extra positionChanged deliveries -
    // which is an extra notch. Both were observed while writing this.
    QQuickItem *stack = findByType(window->contentItem(), QStringLiteral("StackView"));
    QVERIFY(stack);
    QTRY_VERIFY(!stack->property("busy").toBool());

    QQuickItem *page = currentPage(window);
    QQuickItem *terminal = findByQmlTypeIn(page, QStringLiteral("TerminalPage"));
    QVERIFY(terminal);
    auto *session = qobject_cast<MobileTerminalSession *>(
        terminal->property("session").value<QObject *>());
    QVERIFY(session);

    CapturingPty pty;
    session->controller()->setTransport(&pty);

    // Put the pane where a real attached tmux puts it: alternate screen, mouse
    // reporting on, SGR encoding.
    session->controller()->ingestOutput(QByteArrayLiteral(
        "\x1b[?1049h\x1b[?1000h\x1b[?1002h\x1b[?1006h"));
    QTRY_VERIFY(session->screen()->altScreenActive());
    QCOMPARE(session->screen()->mouseEncoding(), VtMouseEncoding::Sgr);

    // By C++ type, not by QML type name: qmlTypeName() reports the class name,
    // which for this one is namespace-qualified ("ch::MobileTerminalView").
    auto *view = qobject_cast<MobileTerminalView *>(
        findItem(page, [](QQuickItem *item) {
            return qobject_cast<MobileTerminalView *>(item) != nullptr;
        }));
    QVERIFY(view);
    const qreal lineHeight = view->lineHeight();
    const qreal cellWidth = view->cellWidth();
    QVERIFY2(lineHeight > 0.0 && cellWidth > 0.0,
             "the view reported no cell metric, so the drag maths cannot run");

    // Three lines per notch, as TerminalPage's gesture defines.
    const qreal step = lineHeight * 3.0;
    const QPointF origin = view->mapToScene(QPointF(0.0, 0.0));

    // Local coordinates inside the view, then the same point in the window.
    const QPointF startLocal(cellWidth * 6.0 + 1.0, lineHeight * 4.0 + 1.0);
    // Two notches DOWN the screen, plus a sliver that must stay a remainder.
    const QPointF endLocal(startLocal.x(), startLocal.y() + step * 2.0 + 2.0);
    const QPoint start = (origin + startLocal).toPoint();
    const QPoint end = (origin + endLocal).toPoint();

    pty.clearWritten();
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(window, end);
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);

    // The cell is the one UNDER THE FINGER at the moment the notch fires, which
    // is what decides which tmux pane scrolls in a split window.
    //
    // Derived from the point the event actually carried, mapped back into the
    // item: a synthesised press takes INTEGER window coordinates, and the item's
    // scene origin is fractional, so predicting from the ideal float lands on
    // the neighbouring row whenever the rounding goes the other way.
    const auto cellOf = [&](const QPoint &windowPoint) {
        const QPointF local = view->mapFromScene(QPointF(windowPoint));
        return QPoint(int(local.x() / cellWidth) + 1,
                      int(local.y() / lineHeight) + 1);
    };
    const QPoint cell = cellOf(end);
    const QByteArray up = "\x1b[<64;" + QByteArray::number(cell.x()) + ';'
                          + QByteArray::number(cell.y()) + 'M';
    // Dragging DOWN reveals OLDER output, so this is wheel UP (64) - and the
    // sliver past two full notches did NOT become a third.
    QCOMPARE(pty.written(), up + up);

    // The local offset is untouched: on the alternate screen it has nowhere to
    // go, and moving it was the original bug.
    QCOMPARE(view->scrollOffset(), 0);

    // The other direction is the other button.
    const QPointF backLocal(startLocal.x(), startLocal.y() - step - 1.0);
    const QPoint back = (origin + backLocal).toPoint();
    pty.clearWritten();
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(window, back);
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, back);
    const QPoint backCell = cellOf(back);
    const int backColumn = backCell.x();
    const int backRow = backCell.y();
    QCOMPARE(pty.written(),
             QByteArray("\x1b[<65;" + QByteArray::number(backColumn) + ';'
                        + QByteArray::number(backRow) + 'M'));

    // A TAP is not a scroll: it raises the keyboard and writes nothing.
    pty.clearWritten();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, start);
    QCOMPARE(pty.written(), QByteArray());

    // And when the program stops asking for mouse events, the same drag falls
    // back to the local offset instead of writing to the PTY. Leave the alt
    // screen too, so there is real scrollback to move through.
    session->controller()->ingestOutput(QByteArrayLiteral(
        "\x1b[?1000l\x1b[?1002l\x1b[?1006l\x1b[?1049l"));
    QTRY_COMPARE(session->screen()->mouseEncoding(), VtMouseEncoding::None);
    for (int line = 0; line < 200; ++line)
        session->controller()->ingestOutput(QByteArrayLiteral("filler\r\n"));
    QTRY_VERIFY(view->maxScrollOffset() > 0);

    pty.clearWritten();
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(window, end);
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);
    QCOMPARE(pty.written(), QByteArray());
    QVERIFY2(view->scrollOffset() > 0,
             "with no mouse reporting the drag must move the local offset");
}

// The key sheet is the longest surface in the client - explanation, key list,
// file pick, name field, paste box, preview, fingerprint - so it is the first
// to outgrow a phone. It used to size itself to that content, and because the
// Close button lives in the Dialog's pinned FOOTER, the dialog growing past the
// window took the only way out with it: on Android the button landed under the
// navigation bar, unreachable.
void TstMobileShell::theKeySheetFitsTheScreenAndScrolls()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);

    // A short window, which is the whole point: 480 is shorter than this sheet's
    // natural height, so the cap and the Flickable both have to do their job.
    // Phone-width but deliberately SHORT, and shown, exactly as grabFrame()
    // does: an unexposed window lays nothing out, so its content item has zero
    // height and the sheet would fall back to its own minimum instead of being
    // constrained by the screen this test is meant to simulate.
    window->resize(412, 480);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QTRY_COMPARE(window->contentItem()->height(), 480.0);

    // The sheet the APP hosts, opened the way the app opens it.
    QQuickItem *connectPage = currentPage(window);
    QCOMPARE(qmlTypeName(connectPage), QStringLiteral("ConnectPage"));
    QObject *sheet = hostedKeySheet(connectPage);
    QVERIFY2(sheet, "ConnectPage does not host a KeyImportSheet");
    QVERIFY(QMetaObject::invokeMethod(sheet, "open"));
    QTRY_VERIFY(sheet->property("visible").toBool());

    // A REAL non-zero bottom inset, injected on the WINDOW.
    //
    // SafeArea attaches to a Window as well as to an Item, and
    // additionalMargins is writable for exactly this purpose, so the shell can
    // be told it has a 200px navigation bar and every consumer must follow.
    // Measured along the way, and worth keeping: a Popup and a Popup's
    // contentItem report ZERO whatever the window says, which is why the sheet
    // is handed its insets by ConnectPage rather than asking SafeArea itself -
    // wiring `SafeArea.margins` onto the Dialog would have been dead code on a
    // device as much as here.
    {
        QQmlComponent inj(&shell.engine);
        inj.setData("import QtQuick\n"
                    "QtObject {\n"
                    "    property var target: null\n"
                    "    property real applied: -1\n"
                    "    function apply(px) {\n"
                    "        target.SafeArea.additionalMargins.bottom = px\n"
                    "        applied = target.SafeArea.additionalMargins.bottom\n"
                    "    }\n"
                    "}\n",
                    QUrl(QStringLiteral("qrc:/tst_mobileshell/inject.qml")));
        QVERIFY2(!inj.isError(), qPrintable(inj.errorString()));
        std::unique_ptr<QObject> injector(inj.create());
        QVERIFY(injector);
        injector->setProperty("target", QVariant::fromValue(window));
        QVERIFY(QMetaObject::invokeMethod(injector.get(), "apply",
                                          QVariant(200.0)));
        QCOMPARE(injector->property("applied").toReal(), 200.0);
    }

    // The window published it and ConnectPage handed it down. Both halves of the
    // chain are load bearing, so both are asserted.
    QTRY_COMPARE(window->property("safeAreaBottom").toReal(), 200.0);
    QTRY_COMPARE(sheet->property("safeBottomInset").toReal(), 200.0);

    const qreal safeTop = sheet->property("safeTop").toReal();
    const qreal safeBottom = sheet->property("safeBottom").toReal();
    QCOMPARE(safeBottom, 200.0);
    QCOMPARE(safeTop, window->property("safeAreaTop").toReal());
    QCOMPARE(sheet->property("topMargin").toReal(), safeTop);
    QCOMPARE(sheet->property("bottomMargin").toReal(), 200.0);

    // Everything below runs WITH the 200px inset in place - restoring it first
    // would leave these assertions describing a case they never exercised.
    //
    // It fits the window minus the navigation bar, minus its own breathing room.
    const qreal available = window->contentItem()->height();
    const qreal sheetHeight = sheet->property("height").toReal();
    QVERIFY2(sheetHeight <= available - safeTop - safeBottom - 32.0 + 0.5,
             qPrintable(QStringLiteral("sheet is %1 tall in a %2 window with "
                                       "insets %3/%4")
                            .arg(sheetHeight)
                            .arg(available)
                            .arg(safeTop)
                            .arg(safeBottom)));

    // The button must clear the NAVIGATION BAR, not merely the window edge, and
    // with a 200px inset injected above that is a real distinction rather than a
    // restatement. This is what the report was about: a Close button inside the
    // window but underneath the bar cannot be tapped.
    auto *footer = sheet->property("footer").value<QQuickItem *>();
    QVERIFY2(footer, "the sheet has no footer");
    QQuickItem *close = findItem(footer, [](QQuickItem *item) {
        return item->objectName() == QStringLiteral("importCloseButton");
    });
    QVERIFY2(close, "the sheet has no Close button");
    const QPointF closeBottom =
        close->mapToScene(QPointF(0.0, close->height()));
    QVERIFY2(closeBottom.y() <= available - safeBottom + 0.5,
             qPrintable(QStringLiteral("Close button bottom is at %1, but the "
                                       "reachable area ends at %2")
                            .arg(closeBottom.y())
                            .arg(available - safeBottom)));

    // And the body scrolls, so capping the height hid nothing. The content is
    // genuinely taller than the viewport, and flicking moves it.
    auto *body = sheet->property("contentItem").value<QQuickItem *>();
    QVERIFY2(body, "the sheet has no contentItem");
    QQuickItem *flick = qobject_cast<QQuickItem *>(body->inherits("QQuickFlickable")
                                                       ? body
                                                       : findByType(body, QStringLiteral("Flickable")));
    QVERIFY(flick);
    const qreal contentHeight = flick->property("contentHeight").toReal();
    QVERIFY2(contentHeight > flick->height(),
             qPrintable(QStringLiteral("content %1 fits viewport %2, so this "
                                       "test proves nothing")
                            .arg(contentHeight)
                            .arg(flick->height())));
    QCOMPARE(flick->property("contentY").toReal(), 0.0);
    flick->setProperty("contentY", 40.0);
    QCOMPARE(flick->property("contentY").toReal(), 40.0);

    // The fingerprint at the very bottom of the body is reachable by scrolling
    // to the end - it is the last thing the sheet shows about a pasted key.
    flick->setProperty("contentY", contentHeight - flick->height());
    QVERIFY(flick->property("contentY").toReal() > 0.0);
}

// Saving a pasted key on the device is permitted, and it is opt-in: the sheet
// must not save one on the way past. This case pins the three properties that
// make it opt-in rather than a default - the offer is off screen and the control
// is inert until an import produces something to save, the control is a BUTTON
// and not a tick box that could arrive pre-ticked, and the warning next to it
// names the cost in plain words - plus the fact that the list tells the three
// storage states apart.
//
// The harness deliberately installs no `keyStore` context property, so the sheet
// runs its degraded path with keyStoreRef == null. That is exactly the state
// "before any import", which is what "not active by default" has to be measured
// in. What it cannot reach is behaviour that needs a live store: that the offer
// APPEARS after a paste import, that tapping the button calls
// saveKeyOnDevice()/writes the file, and that a saved row grows a "Delete file"
// button. Those belong to the store's own case; the presentation branch they
// would exercise is checked here directly through keyStateLabel(), which is why
// that branch lives on the sheet as a function instead of inline in a delegate
// no model ever instantiates.
void TstMobileShell::theKeySheetOffersSavingOnDeviceOnlyAsASeparateTap()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    window->resize(412, 800);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQuickItem *connectPage = currentPage(window);
    QCOMPARE(qmlTypeName(connectPage), QStringLiteral("ConnectPage"));
    QObject *sheet = hostedKeySheet(connectPage);
    QVERIFY2(sheet, "ConnectPage does not host a KeyImportSheet");
    QVERIFY(QMetaObject::invokeMethod(sheet, "open"));
    QTRY_VERIFY(sheet->property("visible").toBool());

    auto *body = sheet->property("contentItem").value<QQuickItem *>();
    QVERIFY2(body, "the sheet has no contentItem");
    const auto byName = [body](const char *name) {
        const QString wanted = QString::fromLatin1(name);
        return findItem(body, [&wanted](QQuickItem *item) {
            return item->objectName() == wanted;
        });
    };

    // Nothing to save, so nothing offered. Freshly opened is the state a user
    // who only ever reads this sheet is in, and it must write nothing.
    QCOMPARE(sheet->property("savableName").toString(), QString());
    QQuickItem *frame = byName("saveKeyOnDeviceFrame");
    QVERIFY2(frame, "the sheet offers no way to save a key on the device");
    QVERIFY2(!frame->property("visible").toBool(),
             "the save offer is on screen before anything has been imported");

    QQuickItem *save = byName("saveKeyOnDeviceButton");
    QVERIFY2(save, "the sheet has no save-on-device button");
    QVERIFY2(!save->property("enabled").toBool(),
             "the save control is live with nothing imported to save");
    // A Button, not a CheckBox or a checkable Button: a tick box is the shape
    // that can be pre-ticked, and asserting it is not checkable is what keeps a
    // later edit from turning this into one.
    QVERIFY2(!save->property("checkable").toBool(),
             "the save control is checkable, so it could arrive pre-ticked");
    QVERIFY2(!save->property("checked").toBool(), "the save control is pre-armed");

    // Keep a plain-text warning beside the explicit save action. Encryption is
    // determined by the imported key's armour, not by this presentation test.
    QQuickItem *warning = byName("saveKeyWarningLabel");
    QVERIFY2(warning, "the save offer has no warning");
    QVERIFY(!warning->property("text").toString().trimmed().isEmpty());
    // Plain text everywhere on mobile (SPEC 7.5): the warning is the last string
    // that should ever be able to render as markup. The enum value is read off
    // the Label's own metaobject rather than written as a literal, because
    // QQuickText::TextFormat only exists in a private header.
    {
        const QMetaObject *meta = warning->metaObject();
        const int index = meta->indexOfEnumerator("TextFormat");
        QVERIFY2(index >= 0, "the warning is not a Text-derived item");
        QCOMPARE(warning->property("textFormat").toInt(),
                 meta->enumerator(index).keyToValue("PlainText"));
    }

    // The standing explanation must no longer claim the client never stores a
    // private key, because with this control on screen that is false.
    QQuickItem *intro = findItem(body, [](QQuickItem *item) {
        return item->property("text").toString().contains(
            QStringLiteral("no ssh-agent"));
    });
    QVERIFY2(intro, "the sheet lost its explanation");
    const QString introText = intro->property("text").toString();
    QVERIFY2(!introText.contains(QStringLiteral("never stores a private key")),
             qPrintable(QStringLiteral("the explanation still claims no key is "
                                       "ever stored: %1").arg(introText)));

    // Three storage states, three different rows. Driven through the sheet's own
    // keyStateLabel(), which is the single place the list decides that text.
    const auto stateLabel = [sheet](const QVariantMap &info) {
        QVariant out;
        const bool called = QMetaObject::invokeMethod(
            sheet, "keyStateLabel", Q_RETURN_ARG(QVariant, out),
            Q_ARG(QVariant, QVariant::fromValue(info)));
        return called ? out.toString() : QStringLiteral("<not called>");
    };
    const QVariantMap sessionOnly{{QStringLiteral("name"), QStringLiteral("k")},
                                  {QStringLiteral("referenced"), false},
                                  {QStringLiteral("saved"), false},
                                  {QStringLiteral("encrypted"), false},
                                  {QStringLiteral("fingerprintAvailable"), false}};
    QVariantMap savedOnDevice = sessionOnly;
    savedOnDevice[QStringLiteral("saved")] = true;
    QVariantMap referenced = sessionOnly;
    referenced[QStringLiteral("referenced")] = true;

    const QString sessionText = stateLabel(sessionOnly);
    const QString savedText = stateLabel(savedOnDevice);
    const QString referencedText = stateLabel(referenced);
    QVERIFY2(savedText != sessionText,
             qPrintable(QStringLiteral("a saved key reads the same as a "
                                       "session-only one: %1").arg(savedText)));
    QVERIFY2(savedText != referencedText,
             qPrintable(QStringLiteral("a saved key reads the same as a file "
                                       "reference: %1").arg(savedText)));
    QVERIFY2(savedText.contains(QStringLiteral("saved on this device")),
             qPrintable(savedText));
    QVERIFY2(sessionText.contains(QStringLiteral("this session")),
             qPrintable(sessionText));
    QVERIFY2(referencedText.contains(QStringLiteral("referenced")),
             qPrintable(referencedText));

    // And the two deletions do not share a sentence. "Remove" has always only
    // forgotten a reference; deleting a saved key unlinks a file, and the
    // confirmation has to say so before the tap that does it.
    QQuickItem *confirm = byName("deleteConfirmLabel");
    QVERIFY2(confirm, "the sheet has no delete confirmation");
    sheet->setProperty("pendingDeleteName", QStringLiteral("k"));
    sheet->setProperty("pendingDeleteFile", false);
    const QString forgetText = confirm->property("text").toString();
    QVERIFY2(forgetText.contains(QStringLiteral("is not deleted")),
             qPrintable(forgetText));
    sheet->setProperty("pendingDeleteFile", true);
    const QString deleteText = confirm->property("text").toString();
    QVERIFY2(deleteText != forgetText, qPrintable(deleteText));
    QVERIFY2(deleteText.contains(QStringLiteral("saved key file")),
             qPrintable(QStringLiteral("the file deletion does not say a file is "
                                       "being deleted: %1").arg(deleteText)));
    QQuickItem *confirmButton = byName("deleteConfirmButton");
    QVERIFY2(confirmButton, "the sheet has no delete confirmation button");
    QCOMPARE(confirmButton->property("text").toString(),
             QStringLiteral("Delete file"));
    sheet->setProperty("pendingDeleteName", QString());
    sheet->setProperty("pendingDeleteFile", false);
}

// A row's buttons are the only way to drop a key, and this case exists because
// they were unreachable while looking entirely normal. The row was an
// ItemDelegate carrying `enabled: false` to express "a row is not a button",
// and Qt propagates EFFECTIVE enabled down the item tree: both buttons inside
// it were disabled however each set its own `enabled: true`. Nothing looked
// wrong - the rows rendered, the store's own tests passed, and every tap did
// nothing at all.
//
// Reachability cannot be measured without a live store, because a button only
// exists for a row and a row only exists for a key. So this drives a REAL
// ch::MobileKeyStore over a temporary app-data root, and takes the saved file's
// ABSENCE from disk at the end as the proof: asserting that a press landed
// would still pass if a disabled ancestor swallowed the click.
void TstMobileShell::aSavedKeyRowsDeleteButtonIsReachableAndErasesTheFile()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());

    ch::MobileKeyStore store(root.path());
    QVERIFY(store.importKeyFromText(QStringLiteral("phone"),
                                    QString::fromLatin1(kShellPlainKey)));
    QVERIFY(store.saveKeyOnDevice(QStringLiteral("phone")));
    const QString saved =
        QDir(root.path()).filePath(QStringLiteral("keys/phone"));
    QVERIFY2(QFile::exists(saved), qPrintable(saved));

    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    window->resize(412, 800);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQmlComponent component(
        &shell.engine,
        QUrl(QStringLiteral("qrc:/qt/qml/CodeHarbor/Mobile/KeyImportSheet.qml")));
    QVERIFY2(!component.isError(), qPrintable(component.errorString()));
    const std::unique_ptr<QObject> sheet(component.create());
    QVERIFY(sheet);
    sheet->setProperty("parent",
                       QVariant::fromValue(window->contentItem()));
    sheet->setProperty("keyStoreRef",
                       QVariant::fromValue(static_cast<QObject *>(&store)));
    QVERIFY(QMetaObject::invokeMethod(sheet.get(), "open"));
    QTRY_VERIFY(sheet->property("visible").toBool());

    auto *body = sheet->property("contentItem").value<QQuickItem *>();
    QVERIFY(body);
    const auto visibleByName = [body](const QString &name) {
        return findItem(body, [&name](QQuickItem *item) {
            return item->objectName() == name && item->isVisible();
        });
    };

    // The ORDER here is load bearing, and two separate faults hid behind it.
    // The list starts 0x0 and is sized by a later layout pass: a row outside
    // its parent's clip rect receives no mouse events however visible and
    // enabled it reports itself to be, so waiting only for `visible` made this
    // test fail against a working button. And sizing the list RECYCLES its
    // delegates, so a Button resolved while the list was still 0x0 is a
    // dangling pointer by the time it has a size - which crashed this test
    // outright. Size the list first, then resolve the row that survived.
    QQuickItem *list = visibleByName(QStringLiteral("keyList"));
    QVERIFY(list);
    QTRY_VERIFY(list->width() > 0 && list->height() > 0);

    // The saved key produced a row, and that row offers the file deletion
    // rather than the reference "Remove".
    QQuickItem *deleteFile = nullptr;
    QTRY_VERIFY(
        (deleteFile = visibleByName(QStringLiteral("deleteSavedKeyFileButton")))
        && deleteFile->width() > 0 && deleteFile->height() > 0);
    QVERIFY2(!visibleByName(QStringLiteral("deleteKeyButton")),
             "a saved row offers \"Remove\", which does not delete the file it "
             "is being tapped for");

    // The regression, named exactly: QQuickItem::isEnabled() is the EFFECTIVE
    // value, so this is false whenever any ancestor is disabled.
    QVERIFY2(deleteFile->isEnabled(),
             "the row's \"Delete file\" button is disabled by an ancestor, so no "
             "tap can ever reach it");

    // Tapping is only meaningful where a finger could land, so this scrolls the
    // target into the sheet's viewport and CONFIRMS it arrived before clicking.
    // Two separate faults made the naive version flaky, both worth naming: the
    // confirmation appears INLINE in a capped, scrolling column, so whether it
    // fell inside the clip rect depended on layout timing and a clipped item
    // silently receives nothing; and the scroll bound has to come from the
    // Flickable's contentHeight, because its contentItem's own height is not
    // the scrollable extent and clamped every scroll back to zero.
    auto *flick = findByType(body, QStringLiteral("Flickable"));
    QVERIFY(flick);
    auto *content = flick->property("contentItem").value<QQuickItem *>();
    QVERIFY(content);

    const auto rectOf = [](QQuickItem *item) {
        return QRectF(item->mapToScene(QPointF(0, 0)),
                      QSizeF(item->width(), item->height()));
    };

    // Scrolls `item` into view and clicks its centre. False if it never became
    // reachable, which is a product fault rather than a slow machine: a control
    // the sheet cannot scroll to is one a user cannot tap.
    const auto tapWhenOnScreen = [&](QQuickItem *item) -> bool {
        for (int attempt = 0; attempt < 100; ++attempt) {
            const qreal extent =
                qMax(0.0, flick->property("contentHeight").toReal()
                              - flick->height());
            const qreal room = qMax(0.0, flick->height() - item->height());
            flick->setProperty(
                "contentY",
                qBound(0.0, content->mapFromItem(item, QPointF(0, 0)).y()
                                - room / 2.0,
                       extent));

            // Inside the CLIP RECT and inside the WINDOW, recomputed every
            // attempt. The viewport check alone is not enough: mid-layout this
            // sheet has produced a RowLayout of width -16 and rows placed at
            // x=417 in a 412-wide window, and a click posted outside the
            // window is either dropped with a warning or lands on whatever is
            // at the clamped point - which could pass against the wrong item.
            // So this is a REQUIREMENT and never a clamp: an unreachable
            // control fails the test instead of being tapped somewhere else.
            const QRectF windowRect(QPointF(0, 0), QSizeF(window->size()));
            if (item->height() > 0 && item->width() > 0
                && rectOf(flick).contains(rectOf(item))
                && windowRect.contains(rectOf(item))) {
                const QPointF centre = item->mapToScene(
                    QPointF(item->width() / 2.0, item->height() / 2.0));
                QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                                  centre.toPoint());
                return true;
            }
            QTest::qWait(20);
        }
        // Both rectangles in full, so a failure names the axis rather than
        // leaving the reader to guess which edge was missed.
        qWarning() << "unreachable:" << item->objectName() << rectOf(item)
                   << "viewport" << rectOf(flick) << "window" << window->size();
        return false;
    };

    QVERIFY2(tapWhenOnScreen(deleteFile),
             "the \"Delete file\" button never became reachable");
    QTRY_COMPARE(sheet->property("pendingDeleteName").toString(),
                 QStringLiteral("phone"));
    QVERIFY(sheet->property("pendingDeleteFile").toBool());

    // Deleting a file is never one tap.
    QVERIFY(QFile::exists(saved));

    // Re-resolved after the layout the confirmation just changed.
    QQuickItem *confirm = nullptr;
    QTRY_VERIFY(
        (confirm = visibleByName(QStringLiteral("deleteConfirmButton")))
        && confirm->width() > 0 && confirm->height() > 0);
    QVERIFY2(confirm->isEnabled(), "the confirmation button is unreachable too");
    QVERIFY2(tapWhenOnScreen(confirm),
             "the delete confirmation never became reachable");

    // The file is gone from disk, and the store agrees it is gone - the whole
    // path from a tap to forgetSavedKey() ran.
    QTRY_VERIFY(!QFile::exists(saved));
    QVERIFY(!store.allKeyNames().contains(QStringLiteral("phone")));
}

void TstMobileShell::aMarkdownLeafLoadsTheMarkdownPage()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    // The fixture's viewer leaf is notes.md, which ch::ViewerHandlerRegistry
    // classifies as markdown — so this also pins the classification the pane
    // list hands the host page.
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));

    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *page = currentPage(window);
    QCOMPARE(qmlTypeName(page), QStringLiteral("PaneHostPage"));
    QQuickItem *loader = paneLoaderOf(page);
    QVERIFY(loader);
    QCOMPARE(loader->property("status").toInt(), 1);  // Loader.Ready
    QVERIFY(loader->property("source").toUrl().toString()
                .endsWith(QStringLiteral("ViewerMarkdownPage.qml")));
    QCOMPARE(countItemsOfType(page, QStringLiteral("ViewerMarkdownPage")), 1);
    grabFrame(shell, QStringLiteral("05-markdown-pane"));
}

void TstMobileShell::paneNavigationPreservesReservedFilenameCharacters()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *host = currentPage(window);
    QVERIFY(host);

    const QString path = QStringLiteral("/srv/s1/notes%2F#draft?.md");
    QVERIFY(callQmlFunction(host, "navigateTo", path));
    const QUrl persisted = host->property("currentUrl").toUrl();
    QCOMPARE(shell.viewers.remotePathFor(persisted), path);
    QVERIFY(persisted.fragment().isEmpty());
    QVERIFY(persisted.query().isEmpty());

    // Going through the picker re-reads the quiet layout update. The new page
    // must decode exactly once, not turn the literal "%2F" into a separator.
    shell.fixture.mobile.back();
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    host = currentPage(window);
    QVERIFY(host);
    QQuickItem *markdown =
        findByQmlTypeIn(host, QStringLiteral("ViewerMarkdownPage"));
    QVERIFY(markdown);
    QCOMPARE(markdown->property("remotePath").toString(), path);
    QCOMPARE(host->property("currentUrl").toUrl(), persisted);
}

void TstMobileShell::aWebLeafKeepsItsAddressAndClosesBackToThePicker()
{
#if !CH_HAVE_QTWEBVIEW
    QSKIP("this build has no Qt WebView, so ViewerWebPage is not in the QML module");
#else
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    const QString address = QStringLiteral("https://example.invalid/docs");
    shell.fixture.answerLayouts(
        shell.fixture.takeLayoutRequests(),
        viewerTreeFor(QStringLiteral("viewer-1"), address),
        terminalTreeFor(QStringLiteral("terminal-1"), QStringLiteral("row-1")));
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *web =
        findByQmlTypeIn(currentPage(window), QStringLiteral("ViewerWebPage"));
    QVERIFY(web);
    QCOMPARE(web->property("webUrl").toString(), address);
    QVERIFY(web->property("schemeAllowed").toBool());
    QQuickItem *close = findItemShowing(web, QStringLiteral("Close"));
    QVERIFY(close);
    QVERIFY(QMetaObject::invokeMethod(close, "clicked"));
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Panes);
    QCOMPARE(qmlTypeName(currentPage(window)), QStringLiteral("PanePickerPage"));
#endif
}

void TstMobileShell::anUnknownKindLandsOnTheUnsupportedPage()
{
    // componentFor() is total by contract. A kind nothing recognises must land on
    // a page that says so, never on an empty screen.
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    shell.fixture.answerLayouts(
        shell.fixture.takeLayoutRequests(),
        viewerTreeFor(QStringLiteral("viewer-1"),
                      QStringLiteral("file:///srv/s1/archive.tar.zst")),
        terminalTreeFor(QStringLiteral("terminal-1"), QStringLiteral("row-1")));

    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *page = currentPage(window);
    QQuickItem *loader = paneLoaderOf(page);
    QVERIFY(loader);
    QCOMPARE(loader->property("source").toUrl().toString().section('/', -1),
             QStringLiteral("ViewerUnsupportedPage.qml"));
    QCOMPARE(countItemsOfType(page, QStringLiteral("ViewerUnsupportedPage")), 1);
    grabFrame(shell, QStringLiteral("06-unsupported-pane"));
}

void TstMobileShell::onlyOnePaneIsEverLoaded()
{
    // The single-pane contract, measured in live items rather than in intent:
    // switching panes must destroy the previous one, not stack a second beside
    // it. A terminal pane holds an SSH PTY channel, so two live at once is a
    // resource leak the user pays for.
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));

    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));
    QQuickItem *host = currentPage(window);
    QVERIFY(host);
    QCOMPARE(countItemsOfType(host, QStringLiteral("TerminalPage")), 1);
    QCOMPARE(countItemsOfType(host, QStringLiteral("ViewerMarkdownPage")), 0);

    // Straight from one pane to another, without going back through the picker.
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    host = currentPage(window);
    QVERIFY(host);
    QCOMPARE(countItemsOfType(host, QStringLiteral("TerminalPage")), 0);
    QCOMPARE(countItemsOfType(host, QStringLiteral("ViewerMarkdownPage")), 1);
}

void TstMobileShell::backFromThePaneUnloadsIt()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));
    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));

    shell.fixture.mobile.back();
    // Back to the picker, and the pane is GONE rather than parked out of sight
    // holding its channel open. Counted over the WHOLE window, not under the
    // picker: a popped page that was merely unparented from the stack is still a
    // live object holding its PTY channel, and counting from the page that
    // replaced it could never have seen one.
    QCOMPARE(qmlTypeName(currentPage(window)), QStringLiteral("PanePickerPage"));
    QCOMPARE(countItemsOfType(window->contentItem(),
                              QStringLiteral("TerminalPage")),
             0);
}

// The unsupported page EXPLAINS itself, and it can only do that if the host tells
// it what it was handed. It derives its whole message from a `kind` property that
// defaults to "binary", so a host that passed nothing told every user the same
// story — "this file is not UTF-8 text" — including for a PDF on a build with no
// PDF engine and for a resource whose scheme no handler claims.
void TstMobileShell::theUnsupportedPageIsToldWhichKindItCouldNotShow()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    // A scheme ch::ViewerHandlerRegistry claims nothing for, which is what makes
    // ch::PaneListModel call the kind "unsupported" rather than "binary".
    shell.fixture.answerLayouts(
        shell.fixture.takeLayoutRequests(),
        viewerTreeFor(QStringLiteral("viewer-1"),
                      QStringLiteral("gopher://example.invalid/0/notes")),
        terminalTreeFor(QStringLiteral("terminal-1"), QStringLiteral("row-1")));

    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *page = currentPage(window);
    QQuickItem *unsupported =
        findByQmlTypeIn(page, QStringLiteral("ViewerUnsupportedPage"));
    QVERIFY2(unsupported, "an unclaimed scheme did not reach the unsupported page");
    QCOMPARE(unsupported->property("kind").toString(),
             QStringLiteral("unsupported"));
}

// The pane header shows the pane's own title until the loaded page reports a
// better one, and it goes back to the pane's title for the NEXT pane. The header
// used to be updated by assigning onto its `text`, which destroys the binding for
// good: the first page that ever reported a title pinned that title onto every
// pane opened afterwards.
void TstMobileShell::thePaneHeaderFollowsTheLoadedPageAndResetsWithThePane()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));

    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));
    QQuickItem *host = currentPage(window);
    QVERIFY(host);
    // The layout's own label for the pane, before anything reports anything.
    QVERIFY(findItemShowing(host, QStringLiteral("terminal-1")));

    // What a page reporting a title does: TerminalPage emits titleRequested for
    // the remote window title, and the host records it here.
    host->setProperty("titleOverride", QStringLiteral("vim README.md"));
    QVERIFY2(findItemShowing(host, QStringLiteral("vim README.md")),
             "the header is not bound to the title the loaded page reported");

    // The next pane. Its own title is what must be shown — the previous pane's
    // reported title belonged to a page that no longer exists.
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    host = currentPage(window);
    QVERIFY(host);
    QCOMPARE(host->property("titleOverride").toString(), QString());
    QVERIFY(findItemShowing(host, QStringLiteral("notes.md")));
    QVERIFY(!findItemShowing(host, QStringLiteral("vim README.md")));
}

// A stage change that skips levels. The stack mirrors ch::MobileAppController's
// stage rather than being pushed by the pages, so a disconnect made from inside a
// pane has to unwind three pages at once — and take the live pane with it.
void TstMobileShell::disconnectingFromAPaneCollapsesTheStackInOneStep()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.openSession(QStringLiteral("s1"), QStringLiteral("viewer-1"),
                              QStringLiteral("terminal-1"));
    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));
    QCOMPARE(stackDepth(window), 4);

    shell.fixture.mobile.disconnect();
    QCOMPARE(stackDepth(window), 1);
    QCOMPARE(qmlTypeName(currentPage(window)), QStringLiteral("ConnectPage"));
    QCOMPARE(countItemsOfType(window->contentItem(),
                              QStringLiteral("TerminalPage")),
             0);
    QCOMPARE(countItemsOfType(window->contentItem(),
                              QStringLiteral("PaneHostPage")),
             0);
}

// The back gesture, and what it must NOT also be. A QML Shortcut is matched
// before the key reaches the focused item, so anything bound here is taken away
// from every page in the shell: Escape would never reach a terminal pane (which
// is how you leave insert mode in vi), and Backspace — which
// QKeySequence::Back includes on Windows — would navigate back instead of
// deleting a character on the desktop-hosted build.
void TstMobileShell::theBackGestureIsNotBoundToAnyTypingKey()
{
    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);

    QObject *shortcut = nullptr;
    const QList<QObject *> children = window->findChildren<QObject *>();
    for (QObject *child : children) {
        if (QString::fromLatin1(child->metaObject()->className())
            == QLatin1String("QQuickShortcut")) {
            shortcut = child;
            break;
        }
    }
    QVERIFY2(shortcut, "the shell declares no back shortcut at all");

    const QList<QKeySequence> bound = boundSequences(shortcut);
    QVERIFY(bound.contains(QKeySequence(QKeyCombination(Qt::Key_Back))));
    QVERIFY2(!bound.contains(QKeySequence(QKeyCombination(Qt::Key_Escape))),
             "Escape is bound to back navigation and can never reach a pane");
    QVERIFY2(!bound.contains(QKeySequence(QKeyCombination(Qt::Key_Backspace))),
             "Backspace is bound to back navigation and can never reach a field");
}

// The error strip is dismissed per MESSAGE, not per wording. Remembering the
// dismissed TEXT hid every later message that happened to read the same — two
// wrong passwords in a row, the same pane refused twice — which leaves the user
// tapping a button that appears to do nothing, with no explanation on screen.
void TstMobileShell::theErrorStripComesBackForTheNextMessage()
{
    QQmlApplicationEngine engine;
    QQmlComponent component(&engine);
    component.setData("import QtQuick\n"
                      "import CodeHarbor.Mobile\n"
                      "MobileErrorBar { width: 400 }\n",
                      QUrl(QStringLiteral("qrc:/tst_mobileshell/errorbar.qml")));
    QVERIFY2(!component.isError(), qPrintable(component.errorString()));
    const QScopedPointer<QObject> bar(component.create());
    QVERIFY(bar);

    const QString failure = QStringLiteral("Authentication failed.");
    bar->setProperty("message", failure);
    QVERIFY(bar->property("showing").toBool());

    // The user closes the strip.
    bar->setProperty("_dismissed", true);
    QVERIFY(!bar->property("showing").toBool());

    // The retry: a progress note, then the very same failure. Both are new
    // messages and both must be shown.
    bar->setProperty("message", QStringLiteral("Connecting"));
    QVERIFY(bar->property("showing").toBool());
    bar->setProperty("message", failure);
    QVERIFY2(bar->property("showing").toBool(),
             "a repeated failure stayed hidden behind an old dismissal");
}

// ---- one viewer page at a time ---------------------------------------------
//
// Every case below was requested by the slice that owns the viewer pages, and
// each one guards a defect that slice had just fixed. They live here because
// this is the target that can build a real page out of the real module and
// answer its RPCs.

// The pane retargeted at another file of the SAME kind. Both files resolve to
// ViewerTextPage, so the inner Loader's `source` string does not change between
// them — and a Loader whose source does not change does not rebuild. The target
// therefore has to be pushed onto the item that is already there; without that
// push the first file's content stayed on screen under the second file's
// address, with nothing to make it re-read.
void TstMobileShell::tappingASecondFileRetargetsTheLoadedViewer()
{
    PageHost host(QStringLiteral("ViewerDirectoryPage"),
                  QStringLiteral(
                      "remotePath: \"/repo/\"\n"
                      "        repoRoot: \"/repo\"\n"
                      // The host's half of the contract, verbatim from
                      // PaneHostPage.navigateTo(): the pane says where it went
                      // and the host assigns that back onto this very item.
                      "        onOpenRequested: function(path) { remotePath = path }"));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    QVector<QJsonObject> listings =
        requestsFor(host.requests(), rpc::kMethodListDirectory);
    QCOMPARE(listings.size(), 1);
    QCOMPARE(requestPath(listings.at(0)), QStringLiteral("/repo"));
    host.deliver(listingFrame(requestId(listings.at(0)), {},
                              {QStringLiteral("a.txt"), QStringLiteral("b.txt")}));

    // Tap the first file. This is what the row delegate's onClicked does, with
    // the row the model gave it.
    QVERIFY(callQmlFunction(page, "activate",
                            QVariantMap{{QStringLiteral("name"),
                                         QStringLiteral("a.txt")},
                                        {QStringLiteral("kind"),
                                         QStringLiteral("file")}}));
    QQuickItem *text = findByQmlTypeIn(page, QStringLiteral("ViewerTextPage"));
    QVERIFY2(text, "a text file did not open the text page inside the pane");
    QCOMPARE(text->property("remotePath").toString(),
             QStringLiteral("/repo/a.txt"));
    QVector<QJsonObject> reads =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.at(0)),
                               QStringLiteral("first file"),
                               QStringLiteral("r1")));

    // The host moves the pane to another file — the leaf's url changed, or the
    // pane was restored somewhere else. The listing is not passed through, so
    // the Loader stays active and its source stays the same.
    page->setProperty("remotePath", QStringLiteral("/repo/b.txt"));

    QCOMPARE(findByQmlTypeIn(page, QStringLiteral("ViewerTextPage")), text);
    QCOMPARE(text->property("remotePath").toString(),
             QStringLiteral("/repo/b.txt"));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    QCOMPARE(requestPath(reads.at(0)), QStringLiteral("/repo/b.txt"));
}

void TstMobileShell::openingMarkdownFromTheDirectoryUsesOneCurrentRootRead()
{
    PageHost host(QStringLiteral("ViewerDirectoryPage"),
                  QStringLiteral("remotePath: \"/repo/\"\n"
                                 "        repoRoot: \"/repo\"\n"
                                 "        onOpenRequested: function(path) { remotePath = path }"));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    const auto listings = requestsFor(host.requests(), rpc::kMethodListDirectory);
    QCOMPARE(listings.size(), 1);
    host.deliver(listingFrame(requestId(listings.first()), {}, {QStringLiteral("note.md")}));

    QVERIFY(callQmlFunction(page, "activate",
                           QVariantMap{{QStringLiteral("name"), QStringLiteral("note.md")},
                                       {QStringLiteral("kind"), QStringLiteral("file")}}));
    QQuickItem *markdown = findByQmlTypeIn(page, QStringLiteral("ViewerMarkdownPage"));
    QVERIFY(markdown);
    QCOMPARE(markdown->property("repoRoot").toString(), QStringLiteral("/repo"));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    QCOMPARE(requestPath(reads.first()), QStringLiteral("/repo/note.md"));
    host.deliver(textReadFrame(requestId(reads.first()), QStringLiteral("# Current note"),
                               QStringLiteral("current-revision")));
    QTRY_VERIFY(!markdown->property("loading").toBool());
    QCOMPARE(markdown->property("errorText").toString(), QString());
    auto *blocks = qobject_cast<MarkdownModel *>(markdown->property("blocks").value<QObject *>());
    QVERIFY(blocks);
    QCOMPARE(blocks->rowCount(), 1);
    QCOMPARE(blocks->data(blocks->index(0), MarkdownModel::TextRole).toString(),
             QStringLiteral("Current note"));
}

// The default viewer pane. A viewer leaf with NO url is "the session root, i.e.
// a directory listing" (ch::PaneListModel), and PaneHostPage resolves that to
// the repository root — which has no trailing slash. The trailing slash is the
// only thing that spells "directory" in this vocabulary, so without the
// repoRoot clause the pane classified its own starting point as a file and drew
// "cannot show this Binary" over a directory it could have listed.
void TstMobileShell::theSessionRootListsEvenWithoutATrailingSlash()
{
    PageHost host(QStringLiteral("ViewerDirectoryPage"),
                  QStringLiteral("repoRoot: \"/repo\"\n"
                                 "        remotePath: \"/repo\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    const QVector<QJsonObject> listings =
        requestsFor(host.requests(), rpc::kMethodListDirectory);
    QCOMPARE(listings.size(), 1);
    QCOMPARE(requestPath(listings.at(0)), QStringLiteral("/repo"));
    QCOMPARE(page->property("contentKind").toString(),
             QStringLiteral("directory"));
    QCOMPARE(countItemsOfType(page, QStringLiteral("ViewerUnsupportedPage")), 0);
}

// One tap, one listing. The pane navigates FIRST and tells the host afterwards,
// so the host's answering assignment names the directory the pane is already
// showing and is ignored; the other order listed the directory twice, once for
// the tap and once for the echo. The tap also renames the pane header, which is
// the only way a single-pane client can say where the user has walked to.
void TstMobileShell::tappingADirectoryListsItExactlyOnceAndRenamesTheHeader()
{
    PageHost host(QStringLiteral("ViewerDirectoryPage"),
                  QStringLiteral(
                      "remotePath: \"/repo/\"\n"
                      "        repoRoot: \"/repo\"\n"
                      "        onOpenRequested: function(path) { remotePath = path }"));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    const QVector<QJsonObject> listings =
        requestsFor(host.requests(), rpc::kMethodListDirectory);
    QCOMPARE(listings.size(), 1);
    host.deliver(listingFrame(requestId(listings.at(0)),
                              {QStringLiteral("src")}, {}));

    QSignalSpy titles(page, SIGNAL(titleRequested(QString)));
    QVERIFY(callQmlFunction(page, "activate",
                            QVariantMap{{QStringLiteral("name"),
                                         QStringLiteral("src")},
                                        {QStringLiteral("kind"),
                                         QStringLiteral("directory")}}));

    const QVector<QJsonObject> afterTap =
        requestsFor(host.requests(), rpc::kMethodListDirectory);
    QCOMPARE(afterTap.size(), 1);
    QCOMPARE(requestPath(afterTap.at(0)), QStringLiteral("/repo/src"));
    QCOMPARE(titles.size(), 1);
    QCOMPARE(titles.at(0).at(0).toString(), QStringLiteral("src"));
}

// "Empty" is a claim, and a page may only make it once the server has answered.
// An empty directory and a directory whose listing is still on the wire looked
// identical — a blank area under an address — and saying "empty" during the
// wait would be wrong for every directory that is not.
void TstMobileShell::anEmptyDirectorySaysSoOnlyOnceItHasAnswered()
{
    PageHost host(QStringLiteral("ViewerDirectoryPage"),
                  QStringLiteral("remotePath: \"/repo/\"\n"
                                 "        repoRoot: \"/repo\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    QQuickItem *notice =
        findItemShowing(page, QStringLiteral("This directory is empty."));
    QVERIFY2(notice, "the empty-directory notice is not in the page at all");
    QVERIFY2(!notice->isVisible(),
             "the pane called a directory empty before the server answered");

    const QVector<QJsonObject> listings =
        requestsFor(host.requests(), rpc::kMethodListDirectory);
    QCOMPARE(listings.size(), 1);
    host.deliver(listingFrame(requestId(listings.at(0)), {}, {}));
    QVERIFY(notice->isVisible());
}

// Leaving a file with unsaved edits ASKS, and until it is answered the page keeps
// naming the file whose bytes are actually in the buffer. The header used to
// follow `remotePath`, which the host has already moved on — so it named the file
// the user was about to open over the buffer of the one they were still editing,
// which is a lie about what the Save button would write.
void TstMobileShell::leavingADirtyBufferAsksFirstAndKeepsNamingTheOpenFile()
{
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/a.txt\"\n"
                                 "        acceptedServerId: \"srv\"\n"
                                 "        devSessionId: \"s1\"\n"
                                 "        paneId: \"p1\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    QVERIFY(openEditor(page, QStringLiteral("one"), QStringLiteral("r1"),
                       host.requests(), host.fixture.transport));
    host.requests();  // the watch and stat the load chains behind itself

    QQuickItem *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    QCOMPARE(editor->property("text").toString(), QStringLiteral("one"));
    editor->setProperty("text", QStringLiteral("one edited"));
    QVERIFY(page->property("dirty").toBool());

    // The host retargets the pane while the buffer is dirty.
    page->setProperty("remotePath", QStringLiteral("/repo/b.txt"));

    QObject *guard = page->findChild<QObject *>(QStringLiteral("unsavedChangesDialog"));
    QVERIFY(guard);
    QVERIFY2(guard->property("visible").toBool(),
             "the pane moved off a dirty buffer without asking");
    QCOMPARE(page->property("openedPath").toString(),
             QStringLiteral("/repo/a.txt"));
    QVERIFY2(findItemShowing(page, QStringLiteral("/repo/a.txt \u2022")),
             "the header named a file the buffer does not hold");
    // Nothing was opened behind the question.
    QVERIFY(requestsFor(host.requests(), rpc::kMethodReadFile).isEmpty());

    // Cancel: the buffer, the header and the pending target are all left alone.
    QVERIFY(QMetaObject::invokeMethod(guard, "reject"));
    QCOMPARE(page->property("openedPath").toString(),
             QStringLiteral("/repo/a.txt"));
    QCOMPARE(page->property("pendingPath").toString(), QString());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("one edited"));
    QVERIFY(page->property("dirty").toBool());
}

// A load landing on a buffer with unsaved edits does not win. The edits stay and
// the revision stays the one they were made against, so the next save reports a
// conflict and the user decides; adopting the incoming revision would let that
// save silently overwrite the very change the content came from.
void TstMobileShell::aLoadLandingOnADirtyBufferKeepsTheEditsAndFlagsAConflict()
{
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/a.txt\"\n"
                                 "        acceptedServerId: \"srv\"\n"
                                 "        devSessionId: \"s1\"\n"
                                 "        paneId: \"p1\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    QObject *controller = openEditor(page, QStringLiteral("one"),
                                     QStringLiteral("r1"), host.requests(),
                                     host.fixture.transport);
    QVERIFY(controller);

    QQuickItem *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    editor->setProperty("text", QStringLiteral("mine"));
    QVERIFY(page->property("dirty").toBool());

    // The file changed on the server and the controller re-read it.
    QVERIFY(QMetaObject::invokeMethod(controller, "contentLoaded",
                                      Q_ARG(QString, QStringLiteral("theirs")),
                                      Q_ARG(QString, QStringLiteral("r2"))));

    QCOMPARE(editor->property("text").toString(), QStringLiteral("mine"));
    QVERIFY2(page->property("conflict").toBool(),
             "the buffer survived the reload but the user was never told");
    QCOMPARE(page->property("revision").toString(), QStringLiteral("r1"));
    QVERIFY(page->property("dirty").toBool());
}

// A keystroke that lands while the write is in flight is not in the file.
// Clearing the dirty flag unconditionally when the save answered disabled the
// Save button over an edit that had never been written anywhere.
void TstMobileShell::anEditMadeWhileASaveIsInFlightStaysUnsaved()
{
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/a.txt\"\n"
                                 "        acceptedServerId: \"srv\"\n"
                                 "        devSessionId: \"s1\"\n"
                                 "        paneId: \"p1\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    QVERIFY(openEditor(page, QStringLiteral("one"), QStringLiteral("r1"),
                       host.requests(), host.fixture.transport));
    host.requests();

    QQuickItem *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    editor->setProperty("text", QStringLiteral("first edit"));

    QQuickItem *save = findItemShowing(page, QStringLiteral("Save"));
    QVERIFY(save);
    QVERIFY(save->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(save, "clicked"));
    const QVector<QJsonObject> writes =
        requestsFor(host.requests(), rpc::kMethodWriteFile);
    QCOMPARE(writes.size(), 1);
    QCOMPARE(requestPath(writes.at(0)), QStringLiteral("/repo/a.txt"));

    // The user keeps typing while the write is on the wire.
    editor->setProperty("text", QStringLiteral("second edit"));
    host.deliver(resultFrame(requestId(writes.at(0)),
                             QJsonObject{{"revision", "r2"}}));

    QVERIFY2(page->property("dirty").toBool(),
             "an edit made during the save was reported as saved");
    QVERIFY2(save->property("enabled").toBool(),
             "the Save button went dead over an unwritten edit");
}

// The FIRST keystroke is reported to the controller immediately, not after the
// 500 ms recovery debounce. reportContent() is also what marks the controller's
// buffer dirty, and ch::EditorController only auto-reloads a buffer it believes
// is clean — so an external change arriving inside the debounce window would
// re-read the file straight over what was just typed. The snapshot write is the
// observable half: it is on the wire before any timer could have fired.
void TstMobileShell::theFirstKeystrokeIsReportedWithoutWaitingForTheDebounce()
{
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/a.txt\"\n"
                                 "        acceptedServerId: \"srv\"\n"
                                 "        devSessionId: \"s1\"\n"
                                 "        paneId: \"p1\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    QVERIFY(openEditor(page, QStringLiteral("one"), QStringLiteral("r1"),
                       host.requests(), host.fixture.transport));
    // Recovery requires both a server-reported directory and this explicit
    // accepted server/session/pane context, not a globally reused raw pane key.
    host.editors.setRecoveryDir(QStringLiteral("/srv/recovery"));
    host.requests();

    QQuickItem *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    editor->setProperty("text", QStringLiteral("o"));

    const QVector<QJsonObject> writes =
        requestsFor(host.requests(), rpc::kMethodWriteFile);
    QCOMPARE(writes.size(), 1);
    const QString recoveryPath = requestPath(writes.at(0));
    QVERIFY(recoveryPath.startsWith(QStringLiteral("/srv/recovery/")));
    QVERIFY(recoveryPath != QStringLiteral("/srv/recovery/p1"));
    // And it was not the debounce that did it: the timer never started.
    QObject *timer = page->findChild<QObject *>(QStringLiteral("recoverySnapshotTimer"));
    QVERIFY(timer);
    QVERIFY(!timer->property("running").toBool());
}

// A CRLF file is split on every line terminator, not on "\n" alone. A carriage
// return left at the end of every line renders as a stray glyph and widens the
// line for wrapping, on a file the desktop shows cleanly.
void TstMobileShell::aCrlfFileIsSplitWithoutCarriageReturns()
{
    PageHost host(QStringLiteral("ViewerTextPage"),
                  QStringLiteral("remotePath: \"/repo/a.txt\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    const QVector<QJsonObject> reads =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.at(0)),
                               QStringLiteral("a\r\nb"), QStringLiteral("r1")));

    QCOMPARE(page->property("lines").toStringList(),
             QStringList({QStringLiteral("a"), QStringLiteral("b")}));
    QQuickItem *lines = page->findChild<QQuickItem *>(QStringLiteral("textLines"));
    QVERIFY(lines);
    QCOMPARE(lines->property("count").toInt(), 2);
    // QTRY, because a ListView creates its delegates when it lays out and not
    // when its model changes: the row items exist a turn of the loop later.
    QTRY_VERIFY(findItemShowing(page, QStringLiteral("a")));
    QTRY_VERIFY(findItemShowing(page, QStringLiteral("b")));
}

// The two list markers, which were the wrong way round. An unordered item gets
// the bullet every reader already knows; an ordered one gets a dash, because
// ch::MarkdownModel carries no ordinal and a bullet would claim the list was
// unnumbered.
void TstMobileShell::anOrderedListItemIsNotDrawnAsABullet()
{
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    const QVector<QJsonObject> reads =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.at(0)),
                               QStringLiteral("- unordered\n\n1. ordered\n"),
                               QStringLiteral("r1")));

    QQuickItem *blocks = page->findChild<QQuickItem *>(QStringLiteral("markdownBlocks"));
    QVERIFY(blocks);
    QCOMPARE(blocks->property("count").toInt(), 2);
    // QTRY for the same reason as the text case: the markers live in delegates.
    QTRY_VERIFY2(findItemShowing(page, QString::fromUtf8("\u2022")),
                 "the unordered item is not drawn with a bullet");
    QTRY_VERIFY2(findItemShowing(page, QString::fromUtf8("\u2013")),
                 "the ordered item is not drawn with a dash");
}

void TstMobileShell::markdownImageAliasesShareCompletion_data()
{
    QTest::addColumn<bool>("fail");
    QTest::newRow("success") << false;
    QTest::newRow("failure") << true;
}

void TstMobileShell::markdownImageAliasesShareCompletion()
{
    QFETCH(bool, fail);
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\"\n"
                                 "        repoRoot: \"/repo\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    host.requests();
    QVERIFY(callQmlFunction(page, "requestImage", QStringLiteral("a.png")));
    QVERIFY(callQmlFunction(page, "requestImage", QStringLiteral("./a.png")));
    const QVector<QJsonObject> resolves =
        requestsFor(host.requests(), rpc::kMethodResolvePath);
    QCOMPARE(resolves.size(), 2);
    for (const QJsonObject &request : resolves)
        host.deliver(resolveFrame(requestId(request), QStringLiteral("/repo/a.png"),
                                  true));
    const QVector<QJsonObject> reads =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QVERIFY(!reads.isEmpty());
    for (const QJsonObject &request : reads) {
        if (fail)
            host.deliver(errorFrame(requestId(request), QStringLiteral("image unavailable")));
        else
            host.deliver(byteReadFrame(requestId(request), pngBytes()));
    }

    const QJSValue pending = page->property("imagePending").value<QJSValue>();
    QVERIFY(pending.property(QStringLiteral("a.png")).isUndefined());
    QVERIFY(pending.property(QStringLiteral("./a.png")).isUndefined());
    const QJSValue results =
        page->property(fail ? "imageRefused" : "imageSources").value<QJSValue>();
    const QString first = results.property(QStringLiteral("a.png")).toString();
    const QString second = results.property(QStringLiteral("./a.png")).toString();
    QVERIFY(!first.isEmpty());
    QCOMPARE(second, first);
    if (fail)
        QCOMPARE(first, QStringLiteral("image unavailable"));
    else
        QCOMPARE(QUrl(first), host.viewers.imageUrl(QStringLiteral("/repo/a.png")));
}

void TstMobileShell::markdownTextPreservesLinesAndWrapsLongTokens()
{
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    const QString token(200, QLatin1Char('Q'));
    host.deliver(textReadFrame(requestId(reads.at(0)),
                               QStringLiteral("alpha\nbeta\n\n**") + token
                                   + QStringLiteral("**\n"), QStringLiteral("r1")));
    QQuickItem *paragraph = nullptr;
    QQuickItem *longWord = nullptr;
    QTRY_VERIFY((paragraph = findNativeTextShowing(host.page(), QStringLiteral("alpha\nbeta"))));
    QTRY_VERIFY((longWord = findNativeTextShowing(host.page(), token)));
    QVERIFY(paragraph->isVisible());
    QCOMPARE(paragraph->property("text").toString(), QStringLiteral("alpha\nbeta"));
    // The plain-text fast path keeps the whole paragraph in one native Text.
    // Check its actual layout, not the old implementation's per-line objects:
    // both explicit lines must be drawn adjacently with normal font metrics.
    QTRY_COMPARE(paragraph->property("lineCount").toInt(), 2);
    const qreal lineHeight = std::ceil(
        QFontMetricsF(paragraph->property("font").value<QFont>()).height());
    QVERIFY(lineHeight > 0);
    QTRY_VERIFY(std::abs(paragraph->height() - 2 * lineHeight) <= 2);
    QVERIFY(longWord->width() <= host.page()->width());
    QTRY_VERIFY(longWord->property("lineCount").toInt() > 2);
    QVERIFY(longWord->height() > paragraph->height());
}

void TstMobileShell::markdownImagesRequireAKnownProjectRoot()
{
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.at(0)),
                               QStringLiteral("![secret](symlink.png)\n"),
                               QStringLiteral("r1")));
    QTRY_VERIFY(host.page()->property("imageRefused").value<QJSValue>()
                    .property(QStringLiteral("symlink.png")).isString());
    const auto requests = host.requests();
    QVERIFY(requestsFor(requests, rpc::kMethodResolvePath).isEmpty());
    QVERIFY(requestsFor(requests, rpc::kMethodReadFile).isEmpty());
}

void TstMobileShell::markdownImageContainmentAnswersMatchTheProjectRoot_data()
{
    QTest::addColumn<bool>("fail");
    QTest::newRow("stale-success") << false;
    QTest::newRow("stale-error") << true;
}

void TstMobileShell::markdownImageContainmentAnswersMatchTheProjectRoot()
{
    QFETCH(bool, fail);
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\"\n"
                                 "        repoRoot: \"/repo\""));
    QVERIFY(showPage(host));
    auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    const QString markdown = QStringLiteral("![badge](a.png)\n");
    host.deliver(textReadFrame(requestId(reads.at(0)), markdown, QStringLiteral("r1")));
    // QTRY_VERIFY evaluates its predicate more than once. Wait on stable page
    // state, then drain the transport exactly once outside that predicate.
    QTRY_VERIFY(host.page()->property("imagePending").value<QJSValue>()
                    .property(QStringLiteral("a.png")).isString());
    const auto oldResolves = requestsFor(host.requests(), rpc::kMethodResolvePath);
    QCOMPARE(oldResolves.size(), 1);

    host.page()->setProperty("repoRoot", QStringLiteral("/other"));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.at(0)), markdown, QStringLiteral("r1")));
    QTRY_VERIFY(host.page()->property("imagePending").value<QJSValue>()
                    .property(QStringLiteral("a.png")).isString());
    const auto currentResolves = requestsFor(host.requests(), rpc::kMethodResolvePath);
    QCOMPARE(currentResolves.size(), 1);

    if (fail)
        host.deliver(errorFrame(requestId(oldResolves.at(0)), QStringLiteral("stale failure")));
    else
        host.deliver(resolveFrame(requestId(oldResolves.at(0)), QStringLiteral("/repo/a.png"), true));
    // Neither a stale permission nor a stale failure may consume the current
    // resolve: one leaks a read, the other strands the current reply.
    QVERIFY(host.requests().isEmpty());
    QCOMPARE(host.page()->property("imagePending").value<QJSValue>()
                 .property(QStringLiteral("a.png")).toString(), QStringLiteral("/repo/a.png"));
    QVERIFY(host.page()->property("imageRefused").value<QJSValue>()
                .property(QStringLiteral("a.png")).isUndefined());
    host.deliver(resolveFrame(requestId(currentResolves.at(0)), QStringLiteral("/repo/a.png"), false));
    QTRY_VERIFY(host.page()->property("imageRefused").value<QJSValue>()
                    .property(QStringLiteral("a.png")).isString());
    QVERIFY(requestsFor(host.requests(), rpc::kMethodReadFile).isEmpty());
}

// An image pane hands its bytes back when it moves on. The cache is LRU-bounded
// so this is not a leak, but an image may be 8 MiB and a phone has better uses
// for that than a picture nobody is looking at.
void TstMobileShell::retargetingTheImagePaneHandsBackTheBytes()
{
    PageHost host(QStringLiteral("ViewerImagePage"),
                  QStringLiteral("remotePath: \"/repo/a.png\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    const QVector<QJsonObject> reads =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.at(0)), pngBytes()));
    QVERIFY(!host.viewers.cachedImageBytes(QStringLiteral("/repo/a.png")).isEmpty());

    page->setProperty("remotePath", QStringLiteral("/repo/b.png"));
    QVERIFY2(host.viewers.cachedImageBytes(QStringLiteral("/repo/a.png")).isEmpty(),
             "the pane kept the previous image's bytes after moving on");

    // And the read the pane ABANDONED on its way past: its reply lands after the
    // release, and must not put bytes into a cache nobody is left to hand back.
    const QVector<QJsonObject> abandoned =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(abandoned.size(), 1);
    QCOMPARE(requestPath(abandoned.at(0)), QStringLiteral("/repo/b.png"));
    page->setProperty("remotePath", QStringLiteral("/repo/c.png"));
    host.deliver(byteReadFrame(requestId(abandoned.at(0)), pngBytes()));
    QVERIFY2(host.viewers.cachedImageBytes(QStringLiteral("/repo/b.png")).isEmpty(),
             "a released request still cached its bytes when it answered");
}

// The app-private PDF spool holds at most the document on screen. It exists only
// because QtQuick.Pdf's PdfDocument takes a URL and nothing else, so every file
// in it is a remote document sitting in this device's cache: one per pane, and
// none once the pane is gone.
//
// Three ways a spool file must go: the pane moving on, the pane dying, and a read
// the pane abandoned mid-flight — that last one is a reply nobody is left to
// release, so if it wrote its file anyway it would sit in the cache until the
// app exits.
void TstMobileShell::thePdfSpoolFileIsDeletedWhenThePaneMovesOnAndWhenItDies()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf, so ViewerPdfPage is not in the QML module");
#else
    const QDir cache(QStandardPaths::writableLocation(QStandardPaths::CacheLocation));
    const QStringList before = cache.entryList({QStringLiteral("pdf-spool-*")},
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);

    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/a.pdf\""));
    QSignalSpy pdfReady(&host.viewers, &MobileViewerService::pdfReady);
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();

    // The abandoned read first: retarget the pane while its reply is still on the
    // wire, then let it land.
    QVector<QJsonObject> reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    QCOMPARE(requestPath(reads.at(0)), QStringLiteral("/repo/a.pdf"));
    page->setProperty("remotePath", QStringLiteral("/repo/b.pdf"));
    const QVector<QJsonObject> live =
        requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(live.size(), 1);
    QCOMPARE(requestPath(live.at(0)), QStringLiteral("/repo/b.pdf"));
    host.deliver(byteReadFrame(requestId(reads.at(0)),
                               QByteArrayLiteral("%PDF-1.4\n")));
    QVERIFY(pdfReady.isEmpty());
    QCOMPARE(cache.entryList({QStringLiteral("pdf-spool-*")},
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name), before);

    // The live one does produce a file.
    host.deliver(byteReadFrame(requestId(live.at(0)),
                               QByteArrayLiteral("%PDF-1.4\n")));
    QCOMPARE(pdfReady.size(), 1);
    const QString secondSpool = pdfReady.last().at(1).toUrl().toLocalFile();
    QVERIFY(QFile::exists(secondSpool));

    // Moving on releases the document that was on screen.
    page->setProperty("remotePath", QStringLiteral("/repo/c.pdf"));
    QVERIFY2(!QFile::exists(secondSpool),
             "the previous document was left in the cache");

    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.at(0)),
                               QByteArrayLiteral("%PDF-1.4\n")));
    QCOMPARE(pdfReady.size(), 2);
    const QString thirdSpool = pdfReady.last().at(1).toUrl().toLocalFile();
    QVERIFY(QFile::exists(thirdSpool));

    // And so does the pane going away. Only the QML object graph is destroyed
    // here: the service outlives it, so this is the PAGE releasing the file and
    // not the service's destructor purging the whole directory.
    host.root.reset();
    QVERIFY2(!QFile::exists(thirdSpool),
             "the document outlived the pane that was showing it");
#endif
}

void TstMobileShell::pdfNativeDocumentClosesBeforeSpoolReleaseAndReopensTheSameSource()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/lifecycle.pdf\""));
    QVERIFY(showPage(host));
    auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), linkedPdfBytes()));
    QQuickItem *page = host.page();
    QQuickItem *view = findPdfView(page);
    QVERIFY(view);
    QQuickItem *raster = nullptr;
    QTRY_VERIFY((raster = findItem(page, [](QQuickItem *item) {
        return isPdfPageImage(item) && item->property("status").toInt() == 1;
    })));
    QObject *wrapper = raster->property("document").value<QObject *>();
    QVERIFY(wrapper);
    auto *native = qobject_cast<QPdfDocument *>(qmlExtendedObject(wrapper));
    QVERIFY(native); // The REAL public extension, not a separate test decoder.
    QCOMPARE(native->status(), QPdfDocument::Status::Ready);
    QCOMPARE(native->pageCount(), 2);
    QCOMPARE(native->pageModel()->rowCount(), 2);
    QVERIFY(!native->render(0, QSize(120, 160)).isNull());
    const QUrl spool = page->property("documentSource").toUrl();
    QVERIFY(QFile::exists(spool.toLocalFile()));
    QCOMPARE(wrapper->property("source").toUrl(), spool);

    QTemporaryDir foreignDirectory;
    QVERIFY(foreignDirectory.isValid());
    QFile foreign(foreignDirectory.filePath(QStringLiteral("foreign.pdf")));
    QVERIFY(foreign.open(QIODevice::WriteOnly));
    const QByteArray bytes = linkedPdfBytes();
    QCOMPARE(foreign.write(bytes), bytes.size());
    foreign.close();
    QVERIFY(!host.viewers.setPdfDocumentSource(wrapper, QUrl::fromLocalFile(foreign.fileName())));
    QUrl decoratedSpool = spool;
    decoratedSpool.setFragment(QStringLiteral("not-the-owned-url"));
    QVERIFY(!host.viewers.setPdfDocumentSource(wrapper, decoratedSpool));
    MobileViewerService otherService(&host.fixture.client);
    QVERIFY(!otherService.setPdfDocumentSource(wrapper, spool));
    QCOMPARE(native->status(), QPdfDocument::Status::Ready);
    QCOMPARE(wrapper->property("source").toUrl(), spool);
    QCOMPARE(native->pageCount(), 2);

    int closesBeforeDeletion = 0;
    bool closedWithEmptyModels = true;
    const auto closeConnection = connect(native, &QPdfDocument::statusChanged, page,
        [&](QPdfDocument::Status status) {
            if (status == QPdfDocument::Status::Null) {
                if (QFile::exists(spool.toLocalFile()))
                    ++closesBeforeDeletion;
                closedWithEmptyModels = closedWithEmptyModels
                    && native->pageCount() == 0 && native->pageModel()->rowCount() == 0
                    && view->property("count").toInt() == 0;
            }
        });
    const auto disconnectClose = qScopeGuard([closeConnection] {
        QObject::disconnect(closeConnection);
    });
    // Logical close must not call the wrapper's broken empty-source setter.
    QVERIFY(page->setProperty("documentSource", QUrl()));
    QCOMPARE(native->status(), QPdfDocument::Status::Null);
    QCOMPARE(native->pageCount(), 0);
    QCOMPARE(view->property("count").toInt(), 0);
    QVERIFY(QFile::exists(spool.toLocalFile()));
    QCOMPARE(wrapper->property("source").toUrl(), spool);
    QCOMPARE(closesBeforeDeletion, 1);
    QVERIFY(closedWithEmptyModels);

    // Unchanged wrapper source: native load() must bypass its same-URL no-op.
    QVERIFY(page->setProperty("documentSource", spool));
    QTRY_COMPARE(native->status(), QPdfDocument::Status::Ready);
    QTRY_COMPARE(view->property("count").toInt(), 2);
    QTRY_VERIFY(findItem(page, [](QQuickItem *item) {
        return isPdfPageImage(item) && item->property("status").toInt() == 1;
    }));
    QVERIFY(!native->render(0, QSize(120, 160)).isNull());
    host.viewers.releasePdf(QStringLiteral("/repo/lifecycle.pdf"));
    QCOMPARE(native->status(), QPdfDocument::Status::Null);
    QCOMPARE(native->pageCount(), 0);
    QCOMPARE(view->property("count").toInt(), 0);
    QCOMPARE(closesBeforeDeletion, 2);
    QVERIFY(closedWithEmptyModels);
    QVERIFY(!QFile::exists(spool.toLocalFile()));
    host.viewers.releasePdf(QStringLiteral("/repo/lifecycle.pdf")); // Idempotent.
    QVERIFY(!host.viewers.setPdfDocumentSource(wrapper, spool));

    // A real page reload re-creates the same digest path after release.
    QVERIFY(callQmlFunction(page, "reload"));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), linkedPdfBytes()));
    QCOMPARE(page->property("documentSource").toUrl(), spool);
    QTRY_COMPARE(native->status(), QPdfDocument::Status::Ready);
    QTRY_VERIFY(findItem(page, [](QQuickItem *item) {
        return isPdfPageImage(item) && item->property("status").toInt() == 1;
    }));
    QVERIFY(callQmlFunction(page, "deactivate"));
    QCOMPARE(native->status(), QPdfDocument::Status::Null);
    QCOMPARE(native->pageCount(), 0);
    QCOMPARE(view->property("count").toInt(), 0);
    QCOMPARE(closesBeforeDeletion, 3);
    QVERIFY(closedWithEmptyModels);
    QVERIFY(!QFile::exists(spool.toLocalFile()));
    QVERIFY(callQmlFunction(page, "deactivate"));
#endif
}

void TstMobileShell::pdfServiceRetirementClosesAllNativeDocumentsBeforeRemovingSpools_data()
{
    QTest::addColumn<QString>("retirement");
    QTest::newRow("transport-loss") << QStringLiteral("loss");
    QTest::newRow("transport-replacement") << QStringLiteral("replacement");
    QTest::newRow("peer-loss-reconnect-publishes-new-spool-in-close-callback")
        << QStringLiteral("loss-new-spool");
    QTest::newRow("client-destruction") << QStringLiteral("client");
    QTest::newRow("service-destruction") << QStringLiteral("service");
}

void TstMobileShell::pdfServiceRetirementClosesAllNativeDocumentsBeforeRemovingSpools()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    QFETCH(QString, retirement);
    FakeTransport transport;
    FakeTransport replacement;
    auto client = std::make_unique<CodeharbordClient>();
    client->setTransport(&transport);
    auto service = std::make_unique<MobileViewerService>(client.get());
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData(QByteArrayLiteral("import QtQuick.Pdf\nPdfDocument {}"),
                      QUrl(QStringLiteral("qrc:/tst_mobileshell/service-pdf.qml")));
    QVERIFY2(!component.isError(), qPrintable(component.errorString()));
    QScopedPointer<QObject> first(component.create());
    QScopedPointer<QObject> second(component.create());
    QVERIFY(first);
    QVERIFY(second);
    auto *firstNative = qobject_cast<QPdfDocument *>(qmlExtendedObject(first.data()));
    auto *secondNative = qobject_cast<QPdfDocument *>(qmlExtendedObject(second.data()));
    QVERIFY(firstNative);
    QVERIFY(secondNative);
    QSignalSpy ready(service.get(), &MobileViewerService::pdfReady);
    const QString path = QStringLiteral("/repo/service.pdf");
    service->requestPdf(path);
    const auto reads = requestsFor(takeRequests(transport), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    transport.deliver(byteReadFrame(requestId(reads.first()), linkedPdfBytes()));
    QCOMPARE(ready.size(), 1);
    const QUrl spool = ready.first().at(1).toUrl();
    const QString spoolFile = spool.toLocalFile();
    const QString spoolDirectory = QFileInfo(spoolFile).absolutePath();
    QVERIFY(QFile::exists(spoolFile));
    QVERIFY(service->setPdfDocumentSource(first.data(), spool));
    QVERIFY(service->setPdfDocumentSource(second.data(), spool));
    for (QPdfDocument *native : {firstNative, secondNative}) {
        QCOMPARE(native->status(), QPdfDocument::Status::Ready);
        QCOMPARE(native->pageCount(), 2);
        QCOMPARE(native->pageModel()->rowCount(), 2);
        QVERIFY(!native->render(0, QSize(120, 160)).isNull());
    }
    int nativeCloses = 0;
    int closesWhileSpoolExists = 0;
    bool emptyModelsAtClose = true;
    int refusedReopens = 0;
    MobileViewerService *retiringService = service.get();
    bool replacementStarted = false;
    bool replacementLoaded = false;
    QUrl replacementSpool;
    QPdfDocument *replacementNative = nullptr;
    QObject observer; // Disconnect before the captured stack variables expire.
    for (QPdfDocument *native : {firstNative, secondNative}) {
        QObject *wrapper = native == firstNative ? first.data() : second.data();
        connect(native, &QPdfDocument::statusChanged, &observer,
            [&, native, wrapper](QPdfDocument::Status status) {
                if (status != QPdfDocument::Status::Null)
                    return;
                ++nativeCloses;
                if (QFile::exists(spoolFile))
                    ++closesWhileSpoolExists;
                emptyModelsAtClose = emptyModelsAtClose
                    && native->pageCount() == 0 && native->pageModel()->rowCount() == 0;
                // A Null observer must not resurrect a document whose spool is
                // about to be unlinked, including inside the service destructor.
                if (!retiringService->setPdfDocumentSource(wrapper, spool))
                    ++refusedReopens;
                if (retirement == QLatin1String("loss-new-spool")
                    && !replacementStarted) {
                    replacementStarted = true;
                    // Rebind inside the old peer's Null callback, then answer
                    // the new generation only after its invalidation broadcast.
                    client->setTransport(&replacement);
                    retiringService->requestPdf(path);
                    const auto freshReads = requestsFor(takeRequests(replacement),
                                                       rpc::kMethodReadFile);
                    if (freshReads.size() != 1)
                        return;
                    replacement.deliver(byteReadFrame(requestId(freshReads.first()),
                                                       linkedPdfBytes()));
                    if (ready.size() != 2)
                        return;
                    replacementSpool = ready.last().at(1).toUrl();
                    QObject *other = native == firstNative ? second.data() : first.data();
                    replacementNative = native == firstNative ? secondNative : firstNative;
                    replacementLoaded =
                        retiringService->setPdfDocumentSource(other, replacementSpool);
                }
            });
    }
    // The QML documents deliberately outlive the service/peer and are NOT
    // deactivated by a page: only production service retirement can close them.
    if (retirement == QLatin1String("loss") || retirement == QLatin1String("loss-new-spool")) {
        transport.close();
        QVERIFY(QMetaObject::invokeMethod(&transport, "readChannelFinished"));
    } else if (retirement == QLatin1String("replacement")) {
        client->setTransport(&replacement);
    } else if (retirement == QLatin1String("client")) {
        client.reset();
    } else {
        service.reset();
    }
    QCOMPARE(nativeCloses, 2);
    QCOMPARE(closesWhileSpoolExists, 2);
    QCOMPARE(refusedReopens, 2);
    QVERIFY(emptyModelsAtClose);
    for (QPdfDocument *native : {firstNative, secondNative}) {
        const bool replaced = native == replacementNative;
        QCOMPARE(native->status(), replaced ? QPdfDocument::Status::Ready
                                            : QPdfDocument::Status::Null);
        QCOMPARE(native->pageCount(), replaced ? 2 : 0);
        QCOMPARE(native->pageModel()->rowCount(), replaced ? 2 : 0);
    }
    QVERIFY(!QFile::exists(spoolFile));
    QVERIFY(!QDir(spoolDirectory).exists());
    if (retirement == QLatin1String("loss-new-spool")) {
        QVERIFY(replacementLoaded);
        QVERIFY(replacementSpool != spool);
        QVERIFY(QFile::exists(replacementSpool.toLocalFile()));
        QVERIFY(!replacementNative->render(0, QSize(120, 160)).isNull());
    }
    if (service) {
        service->releasePdf(path); // The retired lease cannot remove anything twice.
        QVERIFY(!service->setPdfDocumentSource(first.data(), spool));
        if (!replacementSpool.isEmpty()) {
            QCOMPARE(replacementNative->status(), QPdfDocument::Status::Null);
            QVERIFY(!QFile::exists(replacementSpool.toLocalFile()));
        }
    }
#endif
}

void TstMobileShell::pdfDecodersWaitForPositiveViewportGeometry()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/layout.pdf\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), linkedPdfBytes()));
    QQuickItem *view = findPdfView(host.page());
    QVERIFY(view);
    QQuickItem *raster = nullptr;
    QTRY_VERIFY((raster = findItem(host.page(), [](QQuickItem *item) {
        return isPdfPageImage(item) && item->property("status").toInt() == 1;
    })));
    QQuickItem *delegate = raster->parentItem();
    QVERIFY(delegate->property("validGeometry").toBool());
    // Isolate the viewport size from anchors, not from the real page/model.
    QVERIFY(QQmlProperty::write(view, QStringLiteral("anchors.fill"),
                               QVariant::fromValue<QQuickItem *>(nullptr)));
    QVERIFY(view->setProperty("width", 0));
    QCOMPARE(view->width(), 0);
    QCOMPARE(raster->property("source").toUrl(), QUrl());
    QVERIFY(!delegate->property("validGeometry").toBool());
    QVERIFY(!raster->property("document").value<QObject *>());
    const auto selections = findItems(delegate, [](QQuickItem *item) {
        return item->property("renderScale").isValid()
            && item->property("document").isValid();
    });
    QVERIFY(!selections.isEmpty());
    for (QQuickItem *selection : selections) {
        QVERIFY(!selection->property("document").value<QObject *>());
        QVERIFY(selection->property("renderScale").toReal() > 0);
    }
    bool checkedLinkModel = false;
    for (QObject *child : delegate->findChildren<QObject *>()) {
        if (qobject_cast<QAbstractItemModel *>(child)
            && child->property("document").isValid() && child->property("page").isValid()) {
            checkedLinkModel = true;
            QVERIFY(!child->property("document").value<QObject *>());
        }
    }
    QVERIFY(checkedLinkModel);
    QVERIFY(QQmlProperty::write(view, QStringLiteral("anchors.fill"),
                               QVariant::fromValue(host.page())));
    QTRY_VERIFY(findItem(host.page(), [](QQuickItem *item) {
        return isPdfPageImage(item) && item->property("status").toInt() == 1
            && item->parentItem()->property("validGeometry").toBool();
    }));
#endif
}

void TstMobileShell::pdfTransparentPagesPaintWhitePaperWithReadableInk_data()
{
    QTest::addColumn<int>("pageHeight");
    QTest::addColumn<QString>("theme");
    QTest::newRow("portrait-dark") << 400 << QStringLiteral("dark");
    QTest::newRow("portrait-light") << 400 << QStringLiteral("light");
    QTest::newRow("short-slot-dark") << 20 << QStringLiteral("dark");
    QTest::newRow("short-slot-light") << 20 << QStringLiteral("light");
}

void TstMobileShell::pdfTransparentPagesPaintWhitePaperWithReadableInk()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    QFETCH(int, pageHeight);
    QFETCH(QString, theme);
    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/plain.pdf\""));
    AppSettings *settings = host.fixture.controller.settings();
    QVERIFY(settings);
    const QString originalTheme = settings->theme();
    const auto restoreTheme = qScopeGuard([settings, originalTheme] {
        settings->setTheme(originalTheme);
    });
    settings->setTheme(theme);
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), transparentPaperPdfBytes(pageHeight)));
    QQuickItem *raster = nullptr;
    QTRY_VERIFY((raster = findItem(host.page(), [](QQuickItem *item) {
        return isPdfPageImage(item) && item->property("status").toInt() == 1
            && item->property("paintedWidth").toReal() > 0
            && item->property("paintedHeight").toReal() > 0;
    })));
    QObject *wrapper = raster->property("document").value<QObject *>();
    QVERIFY(wrapper);
    auto *native = qobject_cast<QPdfDocument *>(qmlExtendedObject(wrapper));
    QVERIFY(native);
    QCOMPARE(native->status(), QPdfDocument::Status::Ready);
    QCOMPARE(native->pageCount(), 1);
    QImage frame;
    QColor paper;
    QColor ink;
    const auto paperAndInkAreVisible = [&] {
        frame = host.window()->grabWindow();
        if (frame.isNull())
            return false;
        const qreal paintedWidth = raster->property("paintedWidth").toReal();
        const qreal paintedHeight = raster->property("paintedHeight").toReal();
        const qreal left = (raster->width() - paintedWidth) / 2;
        paper = framePixel(host.window(), frame, raster->mapToScene(
            QPointF(left + paintedWidth * 5 / 6, paintedHeight / 2)));
        if (paper.red() < 250 || paper.green() < 250 || paper.blue() < 250)
            return false;
        const QRect glyphArea = frameRect(host.window(), frame, raster->mapRectToScene(
            QRectF(left + 15 * paintedWidth / 300, 0, 140 * paintedWidth / 300,
                   (std::min)(pageHeight, 22) * paintedHeight / pageHeight)));
        return contrastingPixels(frame, glyphArea, paper, &ink) >= 20
            && relativeLuminance(ink) < 0.1;
    };
    // This checks native raster output composited onto real paper, not the
    // Rectangle's color property or a PDF fixture that paints its own backdrop.
    QTRY_VERIFY(paperAndInkAreVisible());
    if (pageHeight == 20) {
        const qreal paintedHeight = raster->property("paintedHeight").toReal();
        const qreal gap = raster->parentItem()->height() - paintedHeight;
        QVERIFY(gap > 8);
        const QColor slot = framePixel(host.window(), frame, raster->mapToScene(
            QPointF(raster->width() / 2, paintedHeight + gap / 2)));
        QVERIFY(relativeLuminance(paper) - relativeLuminance(slot) > 0.05);
    }
#endif
}

void TstMobileShell::pdfLinksNeverLeaveTheAppButInternalNavigationAndZoomWork()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    PdfUrlRecorder recorder;
    QDesktopServices::setUrlHandler(QStringLiteral("ch-pdf-test"), &recorder, "record");
    const auto unregister = qScopeGuard([] {
        QDesktopServices::unsetUrlHandler(QStringLiteral("ch-pdf-test"));
    });
    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/links.pdf\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.at(0)), linkedPdfBytes()));
    QQuickItem *view = host.page()->findChild<QQuickItem *>(QStringLiteral("pdfView"));
    QVERIFY(view);
    QTRY_COMPARE(view->property("count").toInt(), 2);
    QQuickItem *first = nullptr;
    QTRY_VERIFY((first = findItem(host.page(), [](QQuickItem *item) {
        return item->objectName() == QLatin1String("pdfPageImage")
               && item->property("currentFrame").toInt() == 0
               && item->property("status").toInt() == 1; // Image.Ready
    })));
    QQuickItem *selection = findItem(host.page(), [](QQuickItem *item) {
        return item->objectName() == QLatin1String("pdfTextSelection")
               && item->property("page").toInt() == 0;
    });
    QVERIFY(selection);
    const qreal pageScale = first->width() / 300.0;
    const QRect textArea = first->mapRectToScene(
        QRectF(15 * pageScale, 55 * pageScale, 170 * pageScale, 40 * pageScale))
                               .toAlignedRect();
    const QImage unselected = host.window()->grabWindow().copy(textArea);
    QVERIFY(!unselected.isNull());
    QVERIFY(QMetaObject::invokeMethod(selection, "selectAll"));
    QTRY_VERIFY(selection->property("text").toString().contains(QStringLiteral("Selectable text")));
    // PdfSelection supplies geometry, not paint. Its consumer must draw the
    // selected area, not merely change an invisible backend text property.
    QTRY_VERIFY(host.window()->grabWindow().copy(textArea) != unselected);
    QVERIFY(QMetaObject::invokeMethod(selection, "clear"));
    QTRY_COMPARE(host.window()->grabWindow().copy(textArea), unselected);

    const QPoint external = first->mapToScene(QPointF(first->width() / 4, 50)).toPoint();
    QTest::mouseClick(host.window(), Qt::LeftButton, Qt::NoModifier, external);
    QCoreApplication::processEvents();
    QVERIFY(recorder.urls.isEmpty());
    QCOMPARE(view->property("currentPage").toInt(), 0);

    const qreal originalWidth = first->width();
    view->setProperty("zoom", 2);
    QTRY_COMPARE(first->width(), originalWidth * 2);
    view->setProperty("zoom", 1);
    QTRY_COMPARE(first->width(), originalWidth);
    const QPoint internal = first->mapToScene(QPointF(first->width() * 3 / 4, 50)).toPoint();
    QTest::mouseClick(host.window(), Qt::LeftButton, Qt::NoModifier, internal);
    QTRY_COMPARE(view->property("currentPage").toInt(), 1);
    QVERIFY(std::isfinite(view->property("contentX").toReal()));
    QVERIFY(std::isfinite(view->property("contentY").toReal()));
    QVERIFY(recorder.urls.isEmpty());
#endif
}

// A missing native guard must be an actual visible refusal, not a load followed
// by a QML stop(). Native mobile navigation behavior needs platform-level gates.
void TstMobileShell::aWebPageWithoutNativePolicyRefusesToLoadAndExplainsWhy()
{
#if !CH_HAVE_QTWEBVIEW
    QSKIP("this build has no Qt WebView");
#elif defined(Q_OS_ANDROID) || defined(Q_OS_DARWIN)
    QSKIP("this platform has a native policy adapter");
#else
    const QString address = QStringLiteral("https://example.invalid/not-loaded");
    PageHost host(QStringLiteral("ViewerWebPage"),
                  QStringLiteral("webUrl: \"https://example.invalid/not-loaded\""));
    QVERIFY(showPage(host));
    QObject *policy = host.page()->findChild<QObject *>(QStringLiteral("mobileWebViewPolicy"));
    QVERIFY(policy);
    QTRY_VERIFY(!policy->property("errorText").toString().isEmpty());
    QVERIFY(!policy->property("ready").toBool());
    auto *web = host.page()->findChild<QQuickItem *>(QStringLiteral("mobileWebView"));
    QVERIFY(web);
    QVERIFY(web->property("url").toUrl() != QUrl(address));
    QVERIFY(!web->isVisible());
    QQuickItem *explanation = findItemShowing(host.page(), policy->property("errorText").toString());
    QVERIFY(explanation);
    QVERIFY(explanation->isVisible());
#endif
}

// The save offer appears at the BOTTOM of a capped, scrolling column, below the
// paste box and the import button - which is where it belongs, because it is
// about the key that button just loaded. What was reported is that tapping
// import appeared to do nothing at all: the offer was rendered off the bottom of
// the viewport and nothing scrolled to it.
//
// So this measures GEOMETRY, not `visible`. `visible == true` was already true
// when the report was made, which is exactly why it is not the assertion: the
// question is whether a finger and a pair of eyes can find the thing.
//
// Driven through a REAL ch::MobileKeyStore over a temporary app-data root, and
// through the sheet's OWN paste box and import button rather than by calling the
// store: the offer is raised by the store's keyImported() signal, so an import
// that skipped the sheet would skip the code path under test.
void TstMobileShell::theSaveOfferIsScrolledOnScreenAfterAPasteImport()
{
    QTemporaryDir appData;
    QVERIFY(appData.isValid());
    ch::MobileKeyStore store(appData.path());

    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    // A phone, at the size a phone actually is: this sheet's content after an
    // import is ~994px against a ~712px viewport here, so the offer really is
    // below the fold and the case is not a tautology.
    window->resize(412, 892);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQuickItem *connectPage = currentPage(window);
    QCOMPARE(qmlTypeName(connectPage), QStringLiteral("ConnectPage"));
    QObject *sheet = hostedKeySheet(connectPage);
    QVERIFY2(sheet, "ConnectPage does not host a KeyImportSheet");
    sheet->setProperty("keyStoreRef",
                       QVariant::fromValue(static_cast<QObject *>(&store)));

    // Waiting for `opened` and not for `visible`: the Material Dialog runs an
    // enter transition, `visible` turns true when it STARTS, and onOpened -
    // which calls clearInput() - fires when it ends. A paste written in between
    // is wiped, which is a fault of this harness and not of the sheet.
    QSignalSpy openedSpy(sheet, SIGNAL(opened()));
    QVERIFY(QMetaObject::invokeMethod(sheet, "open"));
    QTRY_VERIFY(openedSpy.count() > 0);

    auto *body = sheet->property("contentItem").value<QQuickItem *>();
    QVERIFY(body);
    const auto byName = [body](const char *name) {
        const QString wanted = QString::fromLatin1(name);
        return findItem(body, [&wanted](QQuickItem *item) {
            return item->objectName() == wanted;
        });
    };
    auto *flick = findByType(body, QStringLiteral("Flickable"));
    QVERIFY(flick);
    auto *content = flick->property("contentItem").value<QQuickItem *>();
    QVERIFY(content);

    const auto rectOf = [](QQuickItem *item) {
        return QRectF(item->mapToScene(QPointF(0, 0)),
                      QSizeF(item->width(), item->height()));
    };

    // Same requirement as the delete case: inside the clip rect AND inside the
    // window, re-checked every attempt, because a click outside the window is
    // dropped or lands on whatever the clamped point hits.
    const auto tapWhenOnScreen = [&](QQuickItem *item) -> bool {
        for (int attempt = 0; attempt < 100; ++attempt) {
            const qreal extent =
                qMax(0.0, flick->property("contentHeight").toReal()
                              - flick->height());
            const qreal room = qMax(0.0, flick->height() - item->height());
            flick->setProperty(
                "contentY",
                qBound(0.0, content->mapFromItem(item, QPointF(0, 0)).y()
                                - room / 2.0,
                       extent));

            const QRectF windowRect(QPointF(0, 0), QSizeF(window->size()));
            if (item->height() > 0 && item->width() > 0
                && rectOf(flick).contains(rectOf(item))
                && windowRect.contains(rectOf(item))) {
                const QPointF centre = item->mapToScene(
                    QPointF(item->width() / 2.0, item->height() / 2.0));
                QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                                  centre.toPoint());
                return true;
            }
            QTest::qWait(20);
        }
        qWarning() << "unreachable:" << item->objectName() << rectOf(item)
                   << "viewport" << rectOf(flick) << "window" << window->size();
        return false;
    };

    // The paste, into the sheet's own box. Assigning `text` is what a paste
    // reaches - QQuickTextArea has no separate paste entry point that a test
    // could drive without a system clipboard - and it is the same assignment
    // clearInput() relies on.
    QQuickItem *keyText = byName("keyTextArea");
    QVERIFY(keyText);
    keyText->setProperty("text", QString::fromLatin1(kShellPlainKey));
    QTRY_COMPARE(keyText->property("text").toString().size(),
                 qsizetype(QString::fromLatin1(kShellPlainKey).size()));

    // The button only arms once the sheet's own preview agrees the text is a
    // key, so this also pins that the paste really landed as one.
    QQuickItem *importButton = byName("importButton");
    QVERIFY(importButton);
    QTRY_VERIFY(importButton->property("enabled").toBool());
    QVERIFY2(tapWhenOnScreen(importButton),
             "the import button never became reachable");

    // The store took it, and the sheet raised the offer.
    QTRY_COMPARE(store.allKeyNames().size(), 1);
    QTRY_VERIFY(!sheet->property("savableName").toString().isEmpty());
    QQuickItem *frame = byName("saveKeyOnDeviceFrame");
    QVERIFY2(frame, "the sheet offers no way to save a key on the device");
    QTRY_VERIFY(frame->isVisible() && frame->height() > 0);

    // The whole point. QTRY because a ColumnLayout settles over several passes
    // and the sheet re-asserts the reveal on each of them; what must not happen
    // is that it settles OFF screen.
    const QRectF windowRect(QPointF(0, 0), QSizeF(window->size()));
    QTRY_VERIFY2(rectOf(flick).contains(rectOf(frame))
                     && windowRect.contains(rectOf(frame)),
                 qPrintable(QStringLiteral("the save offer settled at %1, "
                                           "viewport %2, window %3x%4")
                                .arg(QDebug::toString(rectOf(frame)),
                                     QDebug::toString(rectOf(flick)))
                                .arg(window->width())
                                .arg(window->height())));

    // And it was reached by SCROLLING, not by the content happening to fit -
    // otherwise this case would pass on a sheet that never scrolls to anything.
    QVERIFY2(flick->property("contentHeight").toReal() > flick->height(),
             qPrintable(QStringLiteral("content %1 fits viewport %2, so this "
                                       "case proves nothing")
                            .arg(flick->property("contentHeight").toReal())
                            .arg(flick->height())));
    QVERIFY2(flick->property("contentY").toReal() > 0.0,
             "the offer was already on screen without scrolling");

    // The button inside it is the one the user has to be able to reach, so it
    // is checked separately rather than inferred from the Frame.
    QQuickItem *save = byName("saveKeyOnDeviceButton");
    QVERIFY(save);
    QVERIFY(save->isEnabled());
    QVERIFY2(rectOf(flick).contains(rectOf(save))
                 && windowRect.contains(rectOf(save)),
             qPrintable(QStringLiteral("the save button is at %1, viewport %2")
                            .arg(QDebug::toString(rectOf(save)),
                                 QDebug::toString(rectOf(flick)))));
}

// Putting the cursor in the paste box while the sheet is scrolled must bring the
// cursor into view, and must not throw the user back to the top of the sheet.
//
// WHY THE TOP IS WHERE IT ENDED UP. Nothing in the sheet assigns contentY.
// sheetFlick's HEIGHT is a function of its own CONTENT height - it reports
// sheetColumn.implicitHeight as implicitHeight and the Dialog takes
// Math.min(implicitHeight, maxSheetHeight) - so both scroll bounds move whenever
// the column does. QQuickFlickablePrivate::fixup() returns an out-of-bounds
// Flickable to minYExtent, i.e. contentY 0, as soon as the content fits the
// viewport, and it runs from setContentHeight() and geometryChange(): every
// content change and every resize. Measured while writing this: with the sheet
// scrolled to contentY 68, growing the window from 412x892 to 412x1400 lifts the
// cap, makes height == contentHeight == 780 and leaves contentY at 0. On Android
// that resize is the soft keyboard under adjustResize, which is precisely what
// happens when a user touches this box.
//
// The sheet now follows the cursor instead, which both keeps it visible as the
// text grows and brings it back after any of those bounds resets. The scroll
// position this case starts the edit from is therefore contentY 0 - the place
// the fault leaves the user - and it asserts the cursor arrives inside the
// viewport without the reveal running to either extreme.
void TstMobileShell::editingThePasteBoxKeepsTheCursorInView()
{
    QTemporaryDir appData;
    QVERIFY(appData.isValid());
    ch::MobileKeyStore store(appData.path());

    Shell shell;
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    // Deliberately SHORT, the same 480 theKeySheetFitsTheScreenAndScrolls uses:
    // the sheet is then genuinely capped and the paste box genuinely leaves the
    // viewport, which is the state the report was made in.
    window->resize(412, 480);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQuickItem *connectPage = currentPage(window);
    QCOMPARE(qmlTypeName(connectPage), QStringLiteral("ConnectPage"));
    QObject *sheet = hostedKeySheet(connectPage);
    QVERIFY(sheet);
    sheet->setProperty("keyStoreRef",
                       QVariant::fromValue(static_cast<QObject *>(&store)));
    QSignalSpy openedSpy(sheet, SIGNAL(opened()));
    QVERIFY(QMetaObject::invokeMethod(sheet, "open"));
    QTRY_VERIFY(openedSpy.count() > 0);

    auto *body = sheet->property("contentItem").value<QQuickItem *>();
    QVERIFY(body);
    auto *flick = findByType(body, QStringLiteral("Flickable"));
    QVERIFY(flick);
    QQuickItem *keyText = findItem(body, [](QQuickItem *item) {
        return item->objectName() == QStringLiteral("keyTextArea");
    });
    QVERIFY(keyText);

    // A pasted key, so the box holds more than one line and the cursor has
    // somewhere to be.
    keyText->setProperty("text", QString::fromLatin1(kShellPlainKey));
    QTRY_VERIFY(flick->property("contentHeight").toReal() > flick->height());

    const auto cursorSceneRect = [&] {
        const QRectF local = keyText->property("cursorRectangle").toRectF();
        return QRectF(keyText->mapToScene(local.topLeft()), local.size());
    };
    const auto viewportRect = [&] {
        return QRectF(flick->mapToScene(QPointF(0, 0)),
                      QSizeF(flick->width(), flick->height()));
    };

    // The state the report describes: the paste box is somewhere the viewport is
    // not. contentY 0 is chosen because it is where Qt's fixup() leaves this
    // sheet - see above - so this is the recovery being tested and not a
    // hypothetical scroll position.
    const qreal extent = flick->property("contentHeight").toReal()
                         - flick->height();
    QVERIFY(extent > 0.0);
    flick->setProperty("contentY", extent);
    QTRY_COMPARE(flick->property("contentY").toReal(), extent);
    flick->setProperty("contentY", 0.0);
    QTRY_COMPARE(flick->property("contentY").toReal(), 0.0);

    // The setup has to be real: if the box were already on screen at the top,
    // everything below would pass without the sheet scrolling anywhere.
    QVERIFY2(!viewportRect().intersects(
                 QRectF(keyText->mapToScene(QPointF(0, 0)),
                        QSizeF(keyText->width(), keyText->height()))),
             "the paste box is already in view at the top of the sheet, so this "
             "case cannot tell a scroll from a no-op");

    // Now the user touches the box. forceActiveFocus() plus a cursor position is
    // what a tap resolves to, and it is the only way to place the cursor while
    // the box is off screen - which is exactly the situation being fixed.
    QVERIFY(QMetaObject::invokeMethod(keyText, "forceActiveFocus"));
    keyText->setProperty("cursorPosition", 0);
    QTRY_VERIFY(keyText->property("activeFocus").toBool());

    QTRY_VERIFY2(viewportRect().contains(cursorSceneRect()),
                 qPrintable(QStringLiteral("the cursor is at %1, outside the "
                                           "viewport %2 (contentY %3)")
                                .arg(QDebug::toString(cursorSceneRect()),
                                     QDebug::toString(viewportRect()))
                                .arg(flick->property("contentY").toReal())));

    // Far enough and NO FURTHER, at both ends: a reveal that slammed to the
    // bottom would satisfy the check above while throwing away everything the
    // user had in view.
    const qreal revealed = flick->property("contentY").toReal();
    QVERIFY2(revealed > 0.0, "revealing the cursor moved nothing");
    QVERIFY2(revealed < extent,
             qPrintable(QStringLiteral("the reveal ran to the very bottom "
                                       "(contentY %1 of %2)")
                            .arg(revealed)
                            .arg(extent)));

    // Typing keeps it visible. Each key grows the text, which changes
    // sheetColumn.implicitHeight and so re-runs Qt's fixup on both bounds; the
    // cursor has to survive that, every time.
    for (int i = 0; i < 5; ++i) {
        QTest::keyClick(window, Qt::Key_X);
        QTRY_VERIFY2(viewportRect().contains(cursorSceneRect()),
                     qPrintable(QStringLiteral("after keystroke %1 the cursor "
                                               "is at %2, outside viewport %3")
                                    .arg(i)
                                    .arg(QDebug::toString(cursorSceneRect()),
                                         QDebug::toString(viewportRect()))));
    }

    // And a cursor that is already visible moves nothing: a view that re-scrolls
    // on every keystroke fights the user as badly as one that jumps to the top.
    const qreal settled = flick->property("contentY").toReal();
    QTest::keyClick(window, Qt::Key_X);
    QTest::qWait(50);
    QCOMPARE(flick->property("contentY").toReal(), settled);

    // The cap and the pinned footer are what theKeySheetFitsTheScreenAndScrolls
    // guards; restated here because the cursor following is new code in the same
    // Flickable and it must not have started sizing the sheet.
    QVERIFY2(sheet->property("height").toReal()
                 <= window->contentItem()->height() - 32.0 + 0.5,
             "the sheet outgrew the screen while following the cursor");
}

void TstMobileShell::revisitingATextPathDoesNotAcceptItsPreviousRead()
{
    PageHost host(QStringLiteral("ViewerTextPage"),
                  QStringLiteral("remotePath: \"/repo/a.txt\""));
    QVERIFY(showPage(host));
    auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    const int oldA = requestId(reads.first());
    host.page()->setProperty("remotePath", QStringLiteral("/repo/b.txt"));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    const int oldB = requestId(reads.first());
    host.page()->setProperty("remotePath", QStringLiteral("/repo/a.txt"));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(oldA, QStringLiteral("stale A"), QStringLiteral("r1")));
    host.deliver(textReadFrame(oldB, QStringLiteral("stale B"), QStringLiteral("r1")));
    QVERIFY(host.page()->property("loading").toBool());
    QVERIFY(!findItemShowing(host.page(), QStringLiteral("stale A")));
    host.deliver(textReadFrame(requestId(reads.first()), QStringLiteral("current A"),
                               QStringLiteral("r2")));
    QTRY_VERIFY(findItemShowing(host.page(), QStringLiteral("current A")));
    QVERIFY(!host.page()->property("loading").toBool());
}

void TstMobileShell::pdfRastersStayBoundedForTallPagesAtMaximumZoom()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/tall.pdf\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), linkedPdfBytes(40000)));
    QQuickItem *view = host.page()->findChild<QQuickItem *>(QStringLiteral("pdfView"));
    QVERIFY(view);
    QTRY_COMPARE(view->property("count").toInt(), 2);
    view->setProperty("zoom", 8);
    view->setProperty("renderedZoom", 8);
    QQuickItem *image = nullptr;
    QTRY_VERIFY((image = findItem(host.page(), [](QQuickItem *item) {
        return item->objectName() == QLatin1String("pdfPageImage")
               && item->property("currentFrame").toInt() == 0
               && item->property("status").toInt() == 1;
    })));
    const QSize raster = image->property("sourceSize").toSize();
    QVERIFY(raster.width() > 0 && raster.height() > 0);
    QVERIFY(raster.width() <= 8192 && raster.height() <= 8192);
    QVERIFY(qint64(raster.width()) * raster.height() <= 16 * qint64(1024 * 1024));
    QVERIFY(std::isfinite(view->property("contentHeight").toReal()));
#endif
}

void TstMobileShell::markdownImagePrototypeNamesResolveAndLoad_data()
{
    QTest::addColumn<QString>("name");
    QTest::newRow("constructor") << QStringLiteral("constructor");
    QTest::newRow("toString") << QStringLiteral("toString");
    QTest::newRow("__proto__") << QStringLiteral("__proto__");
}

void TstMobileShell::markdownImagePrototypeNamesResolveAndLoad()
{
    QFETCH(QString, name);
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\"\n"
                                 "        repoRoot: \"/repo\""));
    QVERIFY(showPage(host));
    auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.first()),
                               QStringLiteral("![named image](%1)\n").arg(name),
                               QStringLiteral("r1")));
    QTRY_VERIFY(host.page()->property("imagePending").value<QJSValue>().property(name).isString());
    const auto resolves = requestsFor(host.requests(), rpc::kMethodResolvePath);
    QCOMPARE(resolves.size(), 1);
    const QString path = QStringLiteral("/repo/") + name;
    host.deliver(resolveFrame(requestId(resolves.first()), path, true));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    QCOMPARE(requestPath(reads.first()), path);
    host.deliver(byteReadFrame(requestId(reads.first()), pngBytes()));
    QTRY_VERIFY(findItem(host.page(), [](QQuickItem *item) {
        return item->objectName() == QLatin1String("markdownImage")
               && item->property("status").toInt() == 1 && item->isVisible();
    }));
}

void TstMobileShell::markdownLinksAndImagesExposeWorkingAccessibility()
{
    const bool accessibilityWasActive = QAccessible::isActive();
    const auto restoreAccessibility = qScopeGuard([accessibilityWasActive] {
        QAccessible::setActive(accessibilityWasActive);
    });
    QAccessible::setActive(true);
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\"\n"
                                 "        repoRoot: \"/repo\""));
    QVERIFY(showPage(host));
    auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.first()),
                               QStringLiteral("[Documentation](other.md)\n\n![Build status](badge.png)\n"),
                               QStringLiteral("r1")));
    QQuickItem *link = nullptr;
    QTRY_VERIFY((link = findItem(host.page(), [](QQuickItem *item) {
        if (item->objectName() != QLatin1String("markdownInlineRun"))
            return false;
        const QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(item);
        return accessible && accessible->role() == QAccessible::Link
               && accessible->text(QAccessible::Name) == QLatin1String("Documentation");
    })));
    QAccessibleInterface *accessibleInterface = QAccessible::queryAccessibleInterface(link);
    QVERIFY(accessibleInterface);
    QCOMPARE(accessibleInterface->role(), QAccessible::Link);
    QCOMPARE(accessibleInterface->text(QAccessible::Name), QStringLiteral("Documentation"));
    QAccessibleActionInterface *actions = accessibleInterface->actionInterface();
    QVERIFY(actions);
    QVERIFY(actions->actionNames().contains(QAccessibleActionInterface::pressAction()));
    actions->doAction(QAccessibleActionInterface::pressAction());
    QObject *sheet = host.page()->findChild<QObject *>(QStringLiteral("markdownLinkSheet"));
    QVERIFY(sheet);
    QTRY_VERIFY(sheet->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(sheet, "close"));

    QTRY_VERIFY(host.page()->property("imagePending").value<QJSValue>()
                    .property(QStringLiteral("badge.png")).isString());
    const auto resolves = requestsFor(host.requests(), rpc::kMethodResolvePath);
    QCOMPARE(resolves.size(), 1);
    host.deliver(resolveFrame(requestId(resolves.first()), QStringLiteral("/repo/badge.png"), true));
    reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), pngBytes()));
    QQuickItem *image = nullptr;
    QTRY_VERIFY((image = findItem(host.page(), [](QQuickItem *item) {
        return item->objectName() == QLatin1String("markdownImage")
               && item->property("status").toInt() == 1 && item->isVisible();
    })));
    accessibleInterface = QAccessible::queryAccessibleInterface(image);
    QVERIFY(accessibleInterface);
    QCOMPARE(accessibleInterface->role(), QAccessible::Graphic);
    QCOMPARE(accessibleInterface->text(QAccessible::Name), QStringLiteral("Build status"));
}

void TstMobileShell::markdownRefusalReasonsUpdateTheVisibleAltText()
{
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\"\n"
                                 "        repoRoot: \"/repo\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.first()),
                               QStringLiteral("![Build status](badge.png)\n"), QStringLiteral("r1")));
    QTRY_VERIFY(host.page()->property("imagePending").value<QJSValue>()
                    .property(QStringLiteral("badge.png")).isString());
    const auto resolves = requestsFor(host.requests(), rpc::kMethodResolvePath);
    QCOMPARE(resolves.size(), 1);
    host.deliver(errorFrame(requestId(resolves.first()), QStringLiteral("image cannot be resolved")));
    QTRY_VERIFY(findItemShowing(host.page(), QStringLiteral("Build status (image cannot be resolved)")));
}

void TstMobileShell::nestedMarkdownQuotesRetainTheirIndentation()
{
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.first()),
                               QStringLiteral("> outer\n>> inner\n> outer again\n"),
                               QStringLiteral("r1")));
    QQuickItem *outer = nullptr;
    QQuickItem *inner = nullptr;
    QTRY_VERIFY((outer = findItem(host.page(), [](QQuickItem *item) {
        return item->inherits("QQuickText")
               && item->property("text").toString() == QLatin1String("outer");
    })));
    QTRY_VERIFY((inner = findItem(host.page(), [](QQuickItem *item) {
        return item->inherits("QQuickText")
               && item->property("text").toString() == QLatin1String("inner");
    })));
    QTRY_VERIFY(inner->mapToScene(QPointF()).x() > outer->mapToScene(QPointF()).x());
    QVERIFY(inner->width() > 0);
}

void TstMobileShell::deepMarkdownIndentationKeepsTextReadable_data()
{
    QTest::addColumn<bool>("list");
    QTest::newRow("quote") << false;
    QTest::newRow("list") << true;
}

void TstMobileShell::deepMarkdownIndentationKeepsTextReadable()
{
    QFETCH(bool, list);
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/notes.md\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    QString markdown;
    if (list) {
        for (int depth = 0; depth < 39; ++depth)
            markdown += QString(depth * 4, QLatin1Char(' ')) + QStringLiteral("- parent\n");
        markdown += QString(39 * 4, QLatin1Char(' ')) + QStringLiteral("- deepest\n");
    } else {
        markdown = QString(40, QLatin1Char('>')) + QStringLiteral(" deepest\n");
    }
    host.deliver(textReadFrame(requestId(reads.first()), markdown, QStringLiteral("r1")));
    QQuickItem *blocks = host.page()->findChild<QQuickItem *>(QStringLiteral("markdownBlocks"));
    QVERIFY(blocks);
    QTRY_VERIFY(blocks->property("count").toInt() > 0);
    QVERIFY(QMetaObject::invokeMethod(blocks, "forceLayout"));
    QVERIFY(QMetaObject::invokeMethod(blocks, "positionViewAtEnd"));
    QQuickItem *text = nullptr;
    QTRY_VERIFY((text = findItem(host.page(), [](QQuickItem *item) {
        return item->inherits("QQuickText")
               && item->property("text").toString() == QLatin1String("deepest");
    })));
    QVERIFY(text->width() > 0);
    const QRectF bounds = text->mapRectToScene(QRectF(0, 0, text->width(), text->height()));
    QVERIFY(bounds.left() >= 0);
    QVERIFY(bounds.right() <= host.window()->width() + 1);
}

void TstMobileShell::completedConnectionAttemptsForgetUnusedPassphrases_data()
{
    QTest::addColumn<QString>("state");
    QTest::newRow("connected") << QStringLiteral("connected");
    QTest::newRow("error") << QStringLiteral("error");
    QTest::newRow("disconnected") << QStringLiteral("disconnected");
}

void TstMobileShell::completedConnectionAttemptsForgetUnusedPassphrases()
{
    QFETCH(QString, state);
    QTemporaryDir appData;
    QVERIFY(appData.isValid());
    MobileKeyStore store(appData.path());
    ConnectionAttemptState attempt;
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("mobile"), &attempt);
    engine.rootContext()->setContextProperty(QStringLiteral("keyStore"), &store);
    QQmlComponent component(&engine);
    component.setData(
        "import QtQuick\nimport QtQuick.Window\nimport CodeHarbor.Mobile\n"
        "Window { width: 412; height: 892; visible: true;"
        " ConnectPage { anchors.fill: parent } }",
        QUrl(QStringLiteral("qrc:/tst_mobileshell/connection-attempt.qml")));
    QScopedPointer<QObject> root(component.create());
    QVERIFY2(root, qPrintable(component.errorString()));
    auto *window = qobject_cast<QQuickWindow *>(root.data());
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QQuickItem *page = findByQmlTypeIn(window->contentItem(), QStringLiteral("ConnectPage"));
    QVERIFY(page);
    page->setProperty("selectedKeyName", QStringLiteral("key"));
    attempt.setState(QStringLiteral("connecting"));
    store.armPassphrase(QStringLiteral("key"), QStringLiteral("armed secret"));
    QVERIFY(store.hasArmedPassphrase(QStringLiteral("key")));
    for (const QString &name : {QStringLiteral("passphraseField"), QStringLiteral("secretField")}) {
        auto *field = page->findChild<QQuickItem *>(name);
        QVERIFY(field);
        QVERIFY(QMetaObject::invokeMethod(field, "insert", Q_ARG(int, 0),
                                          Q_ARG(QString, QStringLiteral("typed secret"))));
        QVERIFY(QMetaObject::invokeMethod(field, "clear"));
    }
    // No credentialPrompt is emitted: another auth method can succeed, or
    // trust/authentication can fail before the armed passphrase is requested.
    attempt.setState(state);
    QVERIFY(!store.hasArmedPassphrase(QStringLiteral("key")));
    for (const QString &name : {QStringLiteral("passphraseField"), QStringLiteral("secretField")}) {
        auto *field = page->findChild<QQuickItem *>(name);
        QVERIFY(field);
        QCOMPARE(field->property("text").toString(), QString());
        QVERIFY(QMetaObject::invokeMethod(field, "undo"));
        QCOMPARE(field->property("text").toString(), QString());
        QVERIFY(!field->property("canUndo").toBool());
    }
}

void TstMobileShell::queuedEditorSavesKeepNewerEditsUnsaved()
{
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/queued.txt\"\n"
                                 "        acceptedServerId: \"srv\"\n"
                                 "        devSessionId: \"s1\"\n"
                                 "        paneId: \"queued-save\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    QVERIFY(openEditor(page, QStringLiteral("original"), QStringLiteral("r1"),
                       host.requests(), host.fixture.transport));
    host.requests();
    auto *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    QQuickItem *save = findItemShowing(page, QStringLiteral("Save"));
    QVERIFY(save);
    editor->setProperty("text", QStringLiteral("first submitted edit"));
    QVERIFY(QMetaObject::invokeMethod(save, "clicked"));
    auto writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QCOMPARE(writes.size(), 1);
    const int first = requestId(writes.first());

    editor->setProperty("text", QStringLiteral("second submitted edit"));
    QVERIFY(save->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(save, "clicked"));
    QVERIFY(requestsFor(host.requests(), rpc::kMethodWriteFile).isEmpty());
    host.deliver(resultFrame(first, QJsonObject{{"revision", "r2"}}));
    writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QCOMPARE(writes.size(), 1);
    const QJsonObject queued = writes.first().value(QStringLiteral("params")).toObject();
    QCOMPARE(queued.value(QStringLiteral("content")).toString(), QStringLiteral("second submitted edit"));
    QCOMPARE(queued.value(QStringLiteral("expectedRevision")).toString(), QStringLiteral("r2"));

    editor->setProperty("text", QStringLiteral("third, not submitted edit"));
    host.deliver(resultFrame(requestId(writes.first()), QJsonObject{{"revision", "r3"}}));
    QCOMPARE(editor->property("text").toString(), QStringLiteral("third, not submitted edit"));
    QVERIFY(page->property("dirty").toBool());
    QVERIFY(save->property("enabled").toBool());
    QCOMPARE(page->property("revision").toString(), QStringLiteral("r3"));
}

void TstMobileShell::aCleanQueuedEditorSaveAllowsLaterExternalReload()
{
    const QString path = QStringLiteral("/repo/clean-queued.txt");
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/clean-queued.txt\"\n"
                                 "        acceptedServerId: \"srv\"\n"
                                 "        devSessionId: \"s1\"\n"
                                 "        paneId: \"clean-queued-save\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    auto pending = host.requests();
    QObject *controller = openEditor(page, QStringLiteral("original"), QStringLiteral("r1"),
                                     pending, host.fixture.transport);
    QVERIFY(controller);
    pending += host.requests();
    const auto watches = requestsFor(pending, rpc::kMethodWatch);
    QCOMPARE(watches.size(), 1);
    host.deliver(resultFrame(requestId(watches.first()), QJsonObject{{"subscriptionId", "clean-watch"}}));
    for (const auto &stat : requestsFor(pending, rpc::kMethodStat))
        host.deliver(resultFrame(requestId(stat), QJsonObject{{"path", path}, {"kind", "file"},
            {"mode", 0644}, {"writable", true}, {"revision", "r1"}, {"size", 8}}));
    host.requests();
    auto *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    auto *snapshot = page->findChild<QObject *>(QStringLiteral("recoverySnapshotTimer"));
    QQuickItem *save = findItemShowing(page, QStringLiteral("Save"));
    QVERIFY(editor);
    QVERIFY(snapshot);
    QVERIFY(save);
    QSignalSpy observedSnapshot(snapshot, SIGNAL(triggered()));
    editor->setProperty("text", QStringLiteral("submitted A"));
    QVERIFY(QMetaObject::invokeMethod(save, "clicked"));
    auto writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QCOMPARE(writes.size(), 1);
    const int firstWrite = requestId(writes.first());
    editor->setProperty("text", QStringLiteral("submitted B"));
    QVERIFY(QMetaObject::invokeMethod(save, "clicked"));
    QVERIFY(requestsFor(host.requests(), rpc::kMethodWriteFile).isEmpty());
    // Let the actual debounce report B while it is queued behind A.
    QTRY_VERIFY(!observedSnapshot.isEmpty());
    host.requests();
    host.deliver(resultFrame(firstWrite, QJsonObject{{"revision", "r2"}}));
    writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QCOMPARE(writes.size(), 1);
    host.deliver(resultFrame(requestId(writes.first()), QJsonObject{{"revision", "r3"}}));
    QTRY_VERIFY(!controller->property("dirty").toBool());
    QCOMPARE(controller->property("fileState").toString(), QStringLiteral("clean"));
    QVERIFY(!page->property("dirty").toBool());
    host.requests();

    host.deliver(frame({{"jsonrpc", "2.0"},
        {"method", QString::fromLatin1(rpc::kWatchEventNotification)},
        {"params", QJsonObject{{"subscriptionId", "clean-watch"}, {"path", path},
                               {"event", "modified"}, {"revision", "r4"}}}}));
    auto changes = host.requests();
    const auto reads = requestsFor(changes, rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    QCOMPARE(requestPath(reads.first()), path);
    host.deliver(textReadFrame(requestId(reads.first()), QStringLiteral("external replacement"),
                               QStringLiteral("r4")));
    changes += host.requests();
    for (const auto &stat : requestsFor(changes, rpc::kMethodStat))
        host.deliver(resultFrame(requestId(stat), QJsonObject{{"path", path}, {"kind", "file"},
            {"mode", 0644}, {"writable", true}, {"revision", "r4"}, {"size", 20}}));
    QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("external replacement"));
    QVERIFY(!controller->property("dirty").toBool());
    QCOMPARE(controller->property("fileState").toString(), QStringLiteral("clean"));
}

void TstMobileShell::settledAttemptsClosePromptDialogsAndRetireTheirResponses_data()
{
    QTest::addColumn<QString>("state");
    QTest::addColumn<bool>("trust");
    for (const QString &state : {QStringLiteral("connected"), QStringLiteral("error"),
                                 QStringLiteral("disconnected")}) {
        QTest::newRow(qPrintable(state + QStringLiteral("-credential"))) << state << false;
        QTest::newRow(qPrintable(state + QStringLiteral("-host-trust"))) << state << true;
    }
}

void TstMobileShell::settledAttemptsClosePromptDialogsAndRetireTheirResponses()
{
    QFETCH(QString, state);
    QFETCH(bool, trust);
    QTemporaryDir appData;
    QVERIFY(appData.isValid());
    MobileKeyStore store(appData.path());
    ConnectionAttemptState attempt;
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("mobile"), &attempt);
    engine.rootContext()->setContextProperty(QStringLiteral("keyStore"), &store);
    QQmlComponent component(&engine);
    component.setData(
        "import QtQuick\nimport QtQuick.Window\nimport CodeHarbor.Mobile\n"
        "Window { width: 412; height: 892; visible: true;"
        " ConnectPage { anchors.fill: parent } }",
        QUrl(QStringLiteral("qrc:/tst_mobileshell/prompt-retirement.qml")));
    QScopedPointer<QObject> root(component.create());
    QVERIFY2(root, qPrintable(component.errorString()));
    auto *window = qobject_cast<QQuickWindow *>(root.data());
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    auto *page = findByQmlTypeIn(window->contentItem(), QStringLiteral("ConnectPage"));
    QVERIFY(page);
    attempt.setState(QStringLiteral("connecting"));
    QObject *dialog = nullptr;
    if (trust) {
        for (QObject *child : page->findChildren<QObject *>()) {
            if (qmlTypeName(child) == QLatin1String("HostTrustSheet")) {
                dialog = child;
                break;
            }
        }
        QVERIFY(dialog);
        emit attempt.hostKeyPrompt(QStringLiteral("host"), QStringLiteral("SHA256:test"),
                                   QStringLiteral("ssh-ed25519"));
    } else {
        dialog = page->findChild<QObject *>(QStringLiteral("secretDialog"));
        QVERIFY(dialog);
        emit attempt.credentialPrompt(QStringLiteral("user"), QStringLiteral("host"),
                                      QStringLiteral("Password"), QStringLiteral("password"));
    }
    QTRY_VERIFY(dialog->property("visible").toBool());
    if (!trust) {
        auto *field = page->findChild<QQuickItem *>(QStringLiteral("secretField"));
        QVERIFY(field);
        QVERIFY(QMetaObject::invokeMethod(field, "insert", Q_ARG(int, 0),
                                          Q_ARG(QString, QStringLiteral("entered secret"))));
    }
    attempt.setState(state);
    QTRY_VERIFY(!dialog->property("visible").toBool());
    if (trust) {
        QVERIFY(dialog->property("answered").toBool());
        QVERIFY(dialog->property("promptHost").toString().isEmpty());
        QVERIFY(dialog->property("promptFingerprint").toString().isEmpty());
        QVERIFY(dialog->property("promptKeyType").toString().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(dialog, "trust"));
        QVERIFY(attempt.trustReplies.isEmpty());
    } else {
        QVERIFY(!page->property("credentialActive").toBool());
        QVERIFY(page->property("credentialKind").toString().isEmpty());
        QVERIFY(page->property("credentialPrompt").toString().isEmpty());
        auto *field = page->findChild<QQuickItem *>(QStringLiteral("secretField"));
        QVERIFY(field);
        QVERIFY(field->property("text").toString().isEmpty());
        QVERIFY(callQmlFunction(page, "submitSecret"));
        QVERIFY(!attempt.credentialReplies.isEmpty());
        for (const auto &reply : attempt.credentialReplies) {
            QVERIFY(reply.value(QStringLiteral("secret")).toString().isEmpty());
            QVERIFY(reply.value(QStringLiteral("kind")).toString().isEmpty());
        }
    }
}

void TstMobileShell::connectingWhilePassphraseIsFocusedTransfersItBeforeDialing()
{
#if !CH_HAVE_LIBSSH
    QSKIP("encrypted-key import requires the optional libssh parser");
#else
    QTemporaryDir appData;
    QVERIFY(appData.isValid());
    SshConnectionPool pool;
    MobileKeyStore store(appData.path());
    store.setConnectionPool(&pool);
    QVERIFY(store.importKeyFromText(QStringLiteral("encrypted"),
                                    QString::fromLatin1(kShellEncryptedKey)));
    ConnectionAttemptState attempt;
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("mobile"), &attempt);
    engine.rootContext()->setContextProperty(QStringLiteral("keyStore"), &store);
    QQmlComponent component(&engine);
    component.setData(
        "import QtQuick\nimport QtQuick.Window\nimport CodeHarbor.Mobile\n"
        "Window { width: 412; height: 892; visible: true;"
        " ConnectPage { anchors.fill: parent } }",
        QUrl(QStringLiteral("qrc:/tst_mobileshell/focused-connect.qml")));
    QScopedPointer<QObject> root(component.create());
    QVERIFY2(root, qPrintable(component.errorString()));
    auto *window = qobject_cast<QQuickWindow *>(root.data());
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    auto *page = findByQmlTypeIn(window->contentItem(), QStringLiteral("ConnectPage"));
    QVERIFY(page);
    page->setProperty("hostText", QStringLiteral("host.example"));
    page->setProperty("userText", QStringLiteral("user"));
    page->setProperty("nodePathText", QStringLiteral("/usr/bin/node"));
    page->setProperty("selectedKeyName", QStringLiteral("encrypted"));
    auto *field = page->findChild<QQuickItem *>(QStringLiteral("passphraseField"));
    QVERIFY(field);
    QTRY_VERIFY(field->isVisible());
    field->forceActiveFocus();
    QTRY_VERIFY(field->hasActiveFocus());
    QSignalSpy finished(field, SIGNAL(editingFinished()));
    QVERIFY(QMetaObject::invokeMethod(field, "insert", Q_ARG(int, 0),
                                      Q_ARG(QString, QStringLiteral("hunter2"))));
    bool armedBeforeDial = false;
    bool fieldEmptyBeforeDial = false;
    connect(&attempt, &ConnectionAttemptState::connectionRequested, &attempt, [&](const QVariantMap &) {
        armedBeforeDial = store.hasArmedPassphrase(QStringLiteral("encrypted"));
        fieldEmptyBeforeDial = field->property("text").toString().isEmpty();
    });
    QSignalSpy dial(&attempt, &ConnectionAttemptState::connectionRequested);
    QVERIFY(finished.isEmpty());
    QVERIFY(callQmlFunction(page, "connectNow"));
    QCOMPARE(dial.size(), 1);
    QVERIFY(armedBeforeDial);
    QVERIFY(fieldEmptyBeforeDial);
    QVERIFY(finished.isEmpty());
#endif
}

void TstMobileShell::lateRecoveryScopeKeepsEditsAndSeparatesSnapshotTargets()
{
    const QString path = QStringLiteral("/repo/scoped.txt");
    PageHost host(QStringLiteral("ViewerEditorPage"),
                  QStringLiteral("remotePath: \"/repo/scoped.txt\"\n"
                                 "        acceptedServerId: \"pending-server\"\n"
                                 "        paneId: \"stable-pane\""));
    QVERIFY(showPage(host));
    QQuickItem *page = host.page();
    QObject *controller = openEditor(page, QStringLiteral("baseline"), QStringLiteral("r1"),
                                     host.requests(), host.fixture.transport);
    QVERIFY(controller);
    host.editors.setRecoveryDir(QStringLiteral("/srv/recovery"));
    host.requests();
    auto *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    auto *status = page->findChild<QQuickItem *>(QStringLiteral("editorRecoveryStatus"));
    auto *snapshot = page->findChild<QObject *>(QStringLiteral("recoverySnapshotTimer"));
    QVERIFY(editor);
    QVERIFY(status);
    QVERIFY(snapshot);
    QVERIFY(!controller->property("recoveryEnabled").toBool());
    QTRY_VERIFY(status->isVisible());
    editor->setProperty("text", QStringLiteral("edits without a session"));
    QVERIFY(controller->property("dirty").toBool());
    QVERIFY(requestsFor(host.requests(), rpc::kMethodWriteFile).isEmpty());

    page->setProperty("acceptedServerId", QStringLiteral("accepted-server"));
    page->setProperty("devSessionId", QStringLiteral("dev-one"));
    QVERIFY(!controller->property("recoveryEnabled").toBool());
    QTRY_VERIFY(controller->property("recoveryEnabled").toBool());
    QTRY_VERIFY(!status->isVisible());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("edits without a session"));
    QVERIFY(controller->property("dirty").toBool());
    host.requests();
    QSignalSpy snapshots(snapshot, SIGNAL(triggered()));
    editor->setProperty("text", QStringLiteral("first scoped edits"));
    QTRY_VERIFY(!snapshots.isEmpty());
    auto writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QVERIFY(!writes.isEmpty());
    const QString firstPath = requestPath(writes.last());
    const QJsonObject firstEnvelope = QJsonDocument::fromJson(writes.last()
        .value(QStringLiteral("params")).toObject().value(QStringLiteral("content")).toString().toUtf8()).object();
    QCOMPARE(firstEnvelope.value(QStringLiteral("serverId")).toString(), QStringLiteral("accepted-server"));
    QCOMPARE(firstEnvelope.value(QStringLiteral("devSessionId")).toString(), QStringLiteral("dev-one"));
    QCOMPARE(firstEnvelope.value(QStringLiteral("paneId")).toString(), QStringLiteral("stable-pane"));
    QCOMPARE(firstEnvelope.value(QStringLiteral("path")).toString(), path);
    QCOMPARE(firstEnvelope.value(QStringLiteral("content")).toString(), QStringLiteral("first scoped edits"));

    page->setProperty("acceptedServerId", QString());
    QVERIFY(!controller->property("recoveryEnabled").toBool());
    snapshots.clear();
    editor->setProperty("text", QStringLiteral("edits during authority refresh"));
    QTRY_VERIFY(!snapshots.isEmpty());
    QVERIFY(requestsFor(host.requests(), rpc::kMethodWriteFile).isEmpty());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("edits during authority refresh"));
    QVERIFY(controller->property("dirty").toBool());
    page->setProperty("acceptedServerId", QStringLiteral("accepted-server"));
    QTRY_VERIFY(controller->property("recoveryEnabled").toBool());
    QTRY_VERIFY(!status->isVisible());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("edits during authority refresh"));

    page->setProperty("acceptedServerId", QStringLiteral("other-accepted-server"));
    page->setProperty("devSessionId", QStringLiteral("dev-two"));
    QVERIFY(!controller->property("recoveryEnabled").toBool());
    QTRY_VERIFY(status->isVisible());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("edits during authority refresh"));
    QVERIFY(controller->property("dirty").toBool());
    host.requests();
    snapshots.clear();
    editor->setProperty("text", QStringLiteral("edits still owned by the first document"));
    QTRY_VERIFY(!snapshots.isEmpty());
    QVERIFY(!controller->property("recoveryEnabled").toBool());
    writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QVERIFY(writes.isEmpty());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("edits still owned by the first document"));
    QVERIFY(controller->property("dirty").toBool());

    page->setProperty("remotePath", QStringLiteral("/repo/other.txt"));
    QObject *discard = page->findChild<QObject *>(QStringLiteral("unsavedChangesDialog"));
    QVERIFY(discard);
    QTRY_VERIFY(discard->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(discard, "discarded"));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    const auto document = std::find_if(reads.begin(), reads.end(), [](const QJsonObject &request) {
        return requestPath(request) == QLatin1String("/repo/other.txt");
    });
    QVERIFY(document != reads.end());
    host.deliver(textReadFrame(requestId(*document), QStringLiteral("other baseline"), QStringLiteral("r2")));
    host.requests();
    QTRY_VERIFY(controller->property("recoveryEnabled").toBool());
    QTRY_VERIFY(!status->isVisible());
    editor->setProperty("text", QStringLiteral("other document edits"));
    writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QVERIFY(!writes.isEmpty());
    const QString secondPath = requestPath(writes.last());
    QVERIFY(secondPath != firstPath);
    const QJsonObject secondEnvelope = QJsonDocument::fromJson(writes.last()
        .value(QStringLiteral("params")).toObject().value(QStringLiteral("content")).toString().toUtf8()).object();
    QCOMPARE(secondEnvelope.value(QStringLiteral("serverId")).toString(), QStringLiteral("other-accepted-server"));
    QCOMPARE(secondEnvelope.value(QStringLiteral("devSessionId")).toString(), QStringLiteral("dev-two"));
    QCOMPARE(secondEnvelope.value(QStringLiteral("path")).toString(), QStringLiteral("/repo/other.txt"));
    QCOMPARE(secondEnvelope.value(QStringLiteral("content")).toString(), QStringLiteral("other document edits"));

    page->setProperty("remotePath", QStringLiteral("/repo/third.txt"));
    QTRY_VERIFY(discard->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(discard, "discarded"));
    const auto nextReads = requestsFor(host.requests(), rpc::kMethodReadFile);
    const auto nextDocument = std::find_if(nextReads.begin(), nextReads.end(), [](const QJsonObject &request) {
        return requestPath(request) == QLatin1String("/repo/third.txt");
    });
    QVERIFY(nextDocument != nextReads.end());
    host.deliver(textReadFrame(requestId(*nextDocument), QStringLiteral("third baseline"), QStringLiteral("r3")));
    host.requests();
    editor->setProperty("text", QStringLiteral("third document edits"));
    writes = requestsFor(host.requests(), rpc::kMethodWriteFile);
    QVERIFY(!writes.isEmpty());
    const QString thirdPath = requestPath(writes.last());
    QVERIFY(thirdPath != firstPath);
    QVERIFY(thirdPath != secondPath);
    const QJsonObject thirdEnvelope = QJsonDocument::fromJson(writes.last()
        .value(QStringLiteral("params")).toObject().value(QStringLiteral("content")).toString().toUtf8()).object();
    QCOMPARE(thirdEnvelope.value(QStringLiteral("path")).toString(), QStringLiteral("/repo/third.txt"));
    QCOMPARE(thirdEnvelope.value(QStringLiteral("content")).toString(), QStringLiteral("third document edits"));
}

void TstMobileShell::recoveryOffersRetireWhenTheirScopeOrDocumentChanges_data()
{
    QTest::addColumn<bool>("scopeChange");
    QTest::newRow("scope") << true;
    QTest::newRow("document") << false;
}

void TstMobileShell::recoveryOffersRetireWhenTheirScopeOrDocumentChanges()
{
    QFETCH(bool, scopeChange);
    const QString properties = QStringLiteral(
        "remotePath: \"/repo/recovery.txt\"\n"
        "        acceptedServerId: \"accepted-server\"\n"
        "        devSessionId: \"dev-one\"\n"
        "        paneId: \"stable-pane\"");
    QString encodedSnapshot;
    QString snapshotPath;
    {
        PageHost producer(QStringLiteral("ViewerEditorPage"), properties);
        QVERIFY(showPage(producer));
        QVERIFY(openEditor(producer.page(), QStringLiteral("baseline"), QStringLiteral("r1"),
                           producer.requests(), producer.fixture.transport));
        producer.editors.setRecoveryDir(QStringLiteral("/srv/recovery"));
        producer.requests();
        auto *editor = producer.page()->findChild<QQuickItem *>(QStringLiteral("editorText"));
        QVERIFY(editor);
        editor->setProperty("text", QStringLiteral("recoverable edits"));
        const auto writes = requestsFor(producer.requests(), rpc::kMethodWriteFile);
        QCOMPARE(writes.size(), 1);
        snapshotPath = requestPath(writes.first());
        encodedSnapshot = writes.first().value(QStringLiteral("params")).toObject()
            .value(QStringLiteral("content")).toString();
    }
    QVERIFY(!encodedSnapshot.isEmpty());
    const qint64 snapshotSize = encodedSnapshot.toUtf8().size();
    PageHost host(QStringLiteral("ViewerEditorPage"), properties);
    QVERIFY(showPage(host));
    QObject *controller = openEditor(host.page(), QStringLiteral("baseline"), QStringLiteral("r1"),
                                     host.requests(), host.fixture.transport);
    QVERIFY(controller);
    host.editors.setRecoveryDir(QStringLiteral("/srv/recovery"));
    QObject *offer = host.page()->findChild<QObject *>(QStringLiteral("recoveryDialog"));
    QVERIFY(offer);
    // Drive the production probe/read/revision-check sequence with the actual
    // envelope generated above, not a hand-written serialization fixture.
    for (int wave = 0; wave < 8 && !offer->property("visible").toBool(); ++wave) {
        const auto requests = host.requests();
        for (const auto &request : requests) {
            const QString method = request.value(QStringLiteral("method")).toString();
            const QString target = requestPath(request);
            if (method == QLatin1String(rpc::kMethodWatch)) {
                host.deliver(resultFrame(requestId(request), QJsonObject{{"subscriptionId", "recovery-watch"}}));
            } else if (method == QLatin1String(rpc::kMethodStat)) {
                const bool snapshot = target == snapshotPath;
                host.deliver(resultFrame(requestId(request), QJsonObject{
                    {"path", target}, {"kind", "file"}, {"mode", 0644}, {"writable", true},
                    {"revision", snapshot ? "snapshot-r1" : "r1"},
                    {"size", snapshot ? snapshotSize : qint64(8)}}));
            } else if (method == QLatin1String(rpc::kMethodReadFile) && target == snapshotPath) {
                host.deliver(textReadFrame(requestId(request), encodedSnapshot, QStringLiteral("snapshot-r1")));
            }
        }
    }
    QTRY_VERIFY(offer->property("visible").toBool());
    auto *editor = host.page()->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    QString expected = QStringLiteral("baseline");
    if (scopeChange) {
        host.page()->setProperty("acceptedServerId", QString());
        QVERIFY(!controller->property("recoveryEnabled").toBool());
    } else {
        host.page()->setProperty("remotePath", QStringLiteral("/repo/next.txt"));
        const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
        const auto next = std::find_if(reads.begin(), reads.end(), [](const QJsonObject &request) {
            return requestPath(request) == QLatin1String("/repo/next.txt");
        });
        QVERIFY(next != reads.end());
        expected = QStringLiteral("next baseline");
        host.deliver(textReadFrame(requestId(*next), expected, QStringLiteral("r2")));
    }
    QTRY_VERIFY(!offer->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(offer, "accepted"));
    QCOMPARE(editor->property("text").toString(), expected);
    QVERIFY(!host.page()->property("dirty").toBool());
}

void TstMobileShell::replacingAPaneRetiresResourceOwnershipBeforeDeferredDeletion_data()
{
    QTest::addColumn<bool>("pdf");
    QTest::addColumn<bool>("cached");
    QTest::addColumn<bool>("directory");
    QTest::newRow("pending-image") << false << false << false;
    QTest::newRow("cached-image") << false << true << false;
    QTest::newRow("pending-pdf") << true << false << false;
    QTest::newRow("cached-pdf") << true << true << false;
    QTest::newRow("nested-pending-image") << false << false << true;
    QTest::newRow("nested-cached-image") << false << true << true;
    QTest::newRow("nested-pending-pdf") << true << false << true;
    QTest::newRow("nested-cached-pdf") << true << true << true;
}

void TstMobileShell::replacingAPaneRetiresResourceOwnershipBeforeDeferredDeletion()
{
    QFETCH(bool, pdf);
    QFETCH(bool, cached);
    QFETCH(bool, directory);
#if !CH_HAVE_QTPDF
    if (pdf)
        QSKIP("this build has no Qt Pdf");
#endif
    const QString path = pdf ? QStringLiteral("/srv/s1/document.pdf")
                             : QStringLiteral("/srv/s1/photo.png");
    const QString pageType = pdf ? QStringLiteral("ViewerPdfPage")
                                 : QStringLiteral("ViewerImagePage");
    Shell shell;
    shell.engine.addImageProvider(MobileImageProvider::providerId(),
                                  shell.viewers.createImageProvider());
    QVERIFY(shell.window());
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    shell.fixture.answerLayouts(shell.fixture.takeLayoutRequests(),
        viewerTreeFor(QStringLiteral("viewer-1"),
            shell.viewers.fileUrlFor(directory ? QStringLiteral("/srv/s1/") : path).toString()),
        terminalTreeFor(QStringLiteral("terminal-1"), QStringLiteral("row-1")));
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *host = currentPage(shell.window());
    QVERIFY(host);
    if (directory) {
        QQuickItem *browser = findByQmlTypeIn(host, QStringLiteral("ViewerDirectoryPage"));
        QVERIFY(browser);
        QVERIFY(callQmlFunction(browser, "navigate", path));
        host->setProperty("currentUrl", shell.viewers.fileUrlFor(path));
    }
    auto reads = requestsFor(takeRequests(shell.fixture.transport), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    const int abandonedRead = requestId(reads.first());
    QByteArray bytes = pngBytes();
#if CH_HAVE_QTPDF
    if (pdf)
        bytes = linkedPdfBytes();
#endif
    QString oldSpool;
    if (cached) {
        shell.fixture.transport.deliver(byteReadFrame(abandonedRead, bytes));
        QQuickItem *viewer = findByQmlTypeIn(host, pageType);
        QVERIFY(viewer);
        if (pdf) {
            oldSpool = viewer->property("documentSource").toUrl().toLocalFile();
            QVERIFY(QFile::exists(oldSpool));
        } else {
            QVERIFY(!shell.viewers.cachedImageBytes(path).isEmpty());
        }
    }

    // Exercise the real host's unload/load ordering without giving deleteLater
    // a turn between the outgoing and incoming pages.
    QVERIFY(callQmlFunction(host, "reload"));
    reads = requestsFor(takeRequests(shell.fixture.transport), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    if (!oldSpool.isEmpty())
        QVERIFY(!QFile::exists(oldSpool));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    if (!cached)
        shell.fixture.transport.deliver(byteReadFrame(abandonedRead, bytes));
    QQuickItem *replacement = findByQmlTypeIn(host, pageType);
    QVERIFY(replacement);
    QVERIFY(replacement->property("loading").toBool());
    shell.fixture.transport.deliver(byteReadFrame(requestId(reads.first()), bytes));
    QVERIFY(!replacement->property("loading").toBool());
    if (pdf) {
        const QString spool = replacement->property("documentSource").toUrl().toLocalFile();
        QVERIFY(!spool.isEmpty());
        QVERIFY(QFile::exists(spool));
    } else {
        QVERIFY(!replacement->property("imageSource").toUrl().isEmpty());
        QCOMPARE(shell.viewers.cachedImageBytes(path), bytes);
    }
}

void TstMobileShell::replacingMarkdownRetiresImageOwnershipBeforeDeferredDeletion_data()
{
    QTest::addColumn<bool>("directory");
    QTest::addColumn<bool>("cached");
    QTest::newRow("pending") << false << false;
    QTest::newRow("cached") << false << true;
    QTest::newRow("nested-pending") << true << false;
    QTest::newRow("nested-cached") << true << true;
}

void TstMobileShell::replacingMarkdownRetiresImageOwnershipBeforeDeferredDeletion()
{
    QFETCH(bool, directory);
    QFETCH(bool, cached);
    const QString document = QStringLiteral("/srv/s1/note.md");
    const QString image = QStringLiteral("/srv/s1/shared.png");
    const QString markdown = QStringLiteral("![badge](shared.png)");
    Shell shell;
    shell.engine.addImageProvider(MobileImageProvider::providerId(),
                                  shell.viewers.createImageProvider());
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    shell.fixture.answerLayouts(shell.fixture.takeLayoutRequests(),
        viewerTreeFor(QStringLiteral("viewer-1"),
            shell.viewers.fileUrlFor(directory ? QStringLiteral("/srv/s1/") : document).toString()),
        terminalTreeFor(QStringLiteral("terminal-1"), QStringLiteral("row-1")));
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *host = currentPage(shell.window());
    QVERIFY(host);
    if (directory) {
        QQuickItem *browser = findByQmlTypeIn(host, QStringLiteral("ViewerDirectoryPage"));
        QVERIFY(browser);
        QVERIFY(callQmlFunction(browser, "navigate", document));
        host->setProperty("currentUrl", shell.viewers.fileUrlFor(document));
    }
    auto reads = requestsFor(takeRequests(shell.fixture.transport), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    shell.fixture.transport.deliver(textReadFrame(requestId(reads.first()), markdown, QStringLiteral("r1")));
    const auto beginImageRead = [&](QQuickItem *page) {
        if (!callQmlFunction(page, "requestImage", QStringLiteral("shared.png")))
            return QJsonObject();
        const auto resolves = requestsFor(takeRequests(shell.fixture.transport), rpc::kMethodResolvePath);
        const auto resolve = std::find_if(resolves.begin(), resolves.end(), [&](const QJsonObject &request) {
            return requestPath(request) == image;
        });
        if (resolve == resolves.end())
            return QJsonObject();
        shell.fixture.transport.deliver(resolveFrame(requestId(*resolve), image, true));
        const auto imageReads = requestsFor(takeRequests(shell.fixture.transport), rpc::kMethodReadFile);
        return imageReads.size() == 1 ? imageReads.first() : QJsonObject();
    };
    QQuickItem *page = findByQmlTypeIn(host, QStringLiteral("ViewerMarkdownPage"));
    QVERIFY(page);
    const QJsonObject abandonedRead = beginImageRead(page);
    QVERIFY(!abandonedRead.isEmpty());
    if (cached)
        shell.fixture.transport.deliver(byteReadFrame(requestId(abandonedRead), pngBytes()));
    QVERIFY(callQmlFunction(host, "reload"));
    reads = requestsFor(takeRequests(shell.fixture.transport), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    shell.fixture.transport.deliver(textReadFrame(requestId(reads.first()), markdown, QStringLiteral("r2")));
    page = findByQmlTypeIn(host, QStringLiteral("ViewerMarkdownPage"));
    QVERIFY(page);
    const QJsonObject replacementRead = beginImageRead(page);
    QVERIFY(!replacementRead.isEmpty());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    if (!cached)
        shell.fixture.transport.deliver(byteReadFrame(requestId(abandonedRead), pngBytes()));
    QVERIFY(page->property("imageSources").value<QJSValue>()
                .property(QStringLiteral("shared.png")).isUndefined());
    shell.fixture.transport.deliver(byteReadFrame(requestId(replacementRead), pngBytes()));
    QCOMPARE(QUrl(page->property("imageSources").value<QJSValue>()
                      .property(QStringLiteral("shared.png")).toString()), shell.viewers.imageUrl(image));
    QCOMPARE(shell.viewers.cachedImageBytes(image), pngBytes());
}

void TstMobileShell::pdfWidePagesKeepTheLiveDelegateCountBounded()
{
#if !CH_HAVE_QTPDF
    QSKIP("this build has no Qt Pdf");
#else
    PageHost host(QStringLiteral("ViewerPdfPage"),
                  QStringLiteral("remotePath: \"/repo/wide.pdf\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(byteReadFrame(requestId(reads.first()), widePdfBytes(512)));
    QQuickItem *view = host.page()->findChild<QQuickItem *>(QStringLiteral("pdfView"));
    QVERIFY(view);
    QTRY_COMPARE(view->property("count").toInt(), 512);
    QTRY_VERIFY(!findItems(host.page(), isPdfPageImage).isEmpty());
    const auto rasters = findItems(host.page(), isPdfPageImage);
    QVERIFY2(rasters.size() < 40, "subpixel pages instantiated excessive native page models");
    for (QQuickItem *raster : rasters)
        QVERIFY(raster->parentItem()->height() >= 48);
    QTRY_VERIFY(std::any_of(rasters.cbegin(), rasters.cend(), [](QQuickItem *raster) {
        return raster->property("status").toInt() == 1; // A real Image.Ready raster.
    }));
    QVERIFY(callQmlFunction(view, "positionViewAtEnd"));
    QTRY_VERIFY(view->property("contentY").toReal() > view->height());
    QTRY_VERIFY(!findItems(host.page(), isPdfPageImage).isEmpty());
    QTRY_VERIFY(findItems(host.page(), isPdfPageImage).size() < 40);
#endif
}

void TstMobileShell::markdownLargeBlocksKeepNativeItemCountsBounded_data()
{
    QTest::addColumn<bool>("styled");
    QTest::addColumn<int>("words");
    QTest::newRow("plain-large") << false << 6000;
    QTest::newRow("styled-large") << true << 6000;
    QTest::newRow("styled-many-pieces") << true << 600;
}

void TstMobileShell::markdownLargeBlocksKeepNativeItemCountsBounded()
{
    QFETCH(bool, styled);
    QFETCH(int, words);
    const QString body = QStringLiteral("word ").repeated(words).trimmed();
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/large.md\""));
    QVERIFY(showPage(host));
    const auto reads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(reads.size(), 1);
    host.deliver(textReadFrame(requestId(reads.first()),
        styled ? QStringLiteral("**") + body + QStringLiteral("**") : body,
        QStringLiteral("r1")));
    QQuickItem *plain = nullptr;
    QTRY_VERIFY((plain = findNativeTextShowing(host.page(), body)));
    QVERIFY(plain->isVisible());
    QCOMPARE(plain->property("text").toString(), body); // No budget truncation.
    QVERIFY(plain->width() <= host.page()->width());
    QTRY_VERIFY(plain->property("lineCount").toInt() > 2);
    QVERIFY(plain->height() > QFontMetricsF(plain->property("font").value<QFont>()).height());
    QVERIFY(findItems(host.page(), isMarkdownInlineText).size() <= 256);

    // The bound does not remove native styled/link behavior from small blocks.
    host.page()->setProperty("remotePath", QStringLiteral("/repo/small.md"));
    const auto nextReads = requestsFor(host.requests(), rpc::kMethodReadFile);
    QCOMPARE(nextReads.size(), 1);
    host.deliver(textReadFrame(requestId(nextReads.first()),
        QStringLiteral("**bold** [link](https://example.com/)"), QStringLiteral("r2")));
    QQuickItem *bold = nullptr;
    QTRY_VERIFY((bold = findItem(host.page(), [](QQuickItem *item) {
        return isNativeText(item)
            && item->property("text").toString().trimmed() == QLatin1String("bold");
    })));
    QVERIFY(bold->property("font").value<QFont>().bold());
    QQuickItem *link = nullptr;
    QTRY_VERIFY((link = findNativeTextShowing(host.page(), QStringLiteral("link"))));
    QTRY_VERIFY(link->isVisible() && link->width() > 0 && link->height() > 0);
    QVERIFY(!findItems(host.page(), isMarkdownInlineText).isEmpty());
    QTest::mouseClick(host.window(), Qt::LeftButton, Qt::NoModifier,
        link->mapToScene(QPointF(link->width() / 2, link->height() / 2)).toPoint());
    QObject *sheet = host.page()->findChild<QObject *>(QStringLiteral("markdownLinkSheet"));
    QVERIFY(sheet);
    QTRY_VERIFY(sheet->property("visible").toBool());
}

void TstMobileShell::retargetingMarkdownRetiresItsOfferedLink()
{
    PageHost host(QStringLiteral("ViewerMarkdownPage"),
                  QStringLiteral("remotePath: \"/repo/first.md\""));
    QVERIFY(showPage(host));
    QVERIFY(callQmlFunction(host.page(), "offerLink", QStringLiteral("https://example.com/old")));
    QObject *sheet = host.page()->findChild<QObject *>(QStringLiteral("markdownLinkSheet"));
    QVERIFY(sheet);
    QTRY_VERIFY(sheet->property("visible").toBool());
    host.page()->setProperty("remotePath", QStringLiteral("/repo/next.md"));
    QTRY_VERIFY(!sheet->property("visible").toBool());
    QCOMPARE(host.page()->property("pendingLink").toString(), QString());
    // Even a stale accepted callback cannot resurrect the previous document's
    // destination after its confirmation sheet has been retired.
    QVERIFY(QMetaObject::invokeMethod(sheet, "accepted"));
    QVERIFY(!findByQmlTypeIn(host.page(), QStringLiteral("ViewerWebPage")));
}

void TstMobileShell::leavingADirtyEditorThroughEveryBackRouteRequiresDiscard_data()
{
    QTest::addColumn<QString>("route");
    QTest::newRow("pane-header") << QStringLiteral("header");
    QTest::newRow("system-back") << QStringLiteral("back");
    QTest::newRow("window-close") << QStringLiteral("close");
}

void TstMobileShell::leavingADirtyEditorThroughEveryBackRouteRequiresDiscard()
{
    QFETCH(QString, route);
    Shell shell;
    auto *editors = new EditorFactory(&shell.fixture.client, &shell.engine);
    shell.engine.rootContext()->setContextProperty(QStringLiteral("editorFactory"), editors);
    QQuickWindow *window = shell.window();
    QVERIFY(window);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    shell.fixture.listSessions({QStringLiteral("s1")});
    shell.fixture.mobile.selectSession(QStringLiteral("s1"));
    shell.fixture.answerLayouts(shell.fixture.takeLayoutRequests(),
        viewerTreeFor(QStringLiteral("viewer-1"), QStringLiteral("file:///srv/s1/edit.txt")),
        terminalTreeFor(QStringLiteral("terminal-1"), QStringLiteral("row-1")));
    shell.fixture.mobile.selectPane(QStringLiteral("viewer:viewer-1"));
    QQuickItem *host = currentPage(window);
    QVERIFY(host);
    QQuickItem *page = findByQmlTypeIn(host, QStringLiteral("ViewerEditorPage"));
    QVERIFY(page);
    QVERIFY(openEditor(page, QStringLiteral("baseline"), QStringLiteral("r1"),
                       takeRequests(shell.fixture.transport), shell.fixture.transport));
    auto *editor = page->findChild<QQuickItem *>(QStringLiteral("editorText"));
    QVERIFY(editor);
    editor->setProperty("text", QStringLiteral("first edit"));
    editor->setProperty("text", QStringLiteral("newest unsaved edit"));
    QVERIFY(page->property("dirty").toBool());
    QPointer<QObject> guard(page->findChild<QObject *>(QStringLiteral("unsavedChangesDialog")));
    QVERIFY(guard);
    QSignalSpy guardClosed(guard, SIGNAL(closed()));
    QVERIFY(guardClosed.isValid());
    const auto requestBack = [&] {
        if (route == QLatin1String("back")) {
            QTest::keyClick(window, Qt::Key_Back);
            return true;
        }
        if (route == QLatin1String("close")) {
            window->close();
            return true;
        }
        QQuickItem *arrow = findItemShowing(host, QStringLiteral("\u2039"));
        return arrow && QMetaObject::invokeMethod(arrow->parentItem(), "clicked");
    };
    QVERIFY(requestBack());
    QTRY_VERIFY(guard && guard->property("opened").toBool());
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Pane);
    QVERIFY(window->isVisible());
    QCOMPARE(editor->property("text").toString(), QStringLiteral("newest unsaved edit"));
    // Consent belongs to this exact document/controller/server/session/pane,
    // not whatever logical context happens to be bound when a reply arrives.
    const QString originalSession = page->property("devSessionId").toString();
    page->setProperty("devSessionId", QStringLiteral("retargeted-session"));
    QTRY_VERIFY(!guard->property("visible").toBool());
    QTRY_COMPARE(guardClosed.size(), 1);
    QVERIFY(QMetaObject::invokeMethod(guard, "discarded"));
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Pane);
    QCOMPARE(editor->property("text").toString(), QStringLiteral("newest unsaved edit"));
    QVERIFY(page->property("dirty").toBool());
    page->setProperty("devSessionId", originalSession);
    QVERIFY(requestBack());
    QTRY_VERIFY(guard && guard->property("opened").toBool());
    QVERIFY(QMetaObject::invokeMethod(guard, "reject"));
    QTRY_COMPARE(guardClosed.size(), 2);
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Pane);
    QCOMPARE(editor->property("text").toString(), QStringLiteral("newest unsaved edit"));
    QVERIFY(page->property("dirty").toBool());
    QVERIFY(requestBack());
    QTRY_VERIFY(guard && guard->property("opened").toBool());
    QPointer<QObject> retiredGuard(guard);
    QPointer<QQuickItem> retiredPage(page);
    QVERIFY(QMetaObject::invokeMethod(guard, "discarded"));
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Panes);
    QTRY_COMPARE(qmlTypeName(currentPage(window)), QStringLiteral("PanePickerPage"));
    // A second confirmation and an outgoing page's late close signal must not
    // retreat the picker again or close the subsequently selected terminal.
    if (retiredGuard)
        QVERIFY(QMetaObject::invokeMethod(retiredGuard, "discarded"));
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Panes);
    shell.fixture.mobile.selectPane(QStringLiteral("terminal:terminal-1"));
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Pane);
    if (retiredPage)
        QVERIFY(QMetaObject::invokeMethod(retiredPage, "closeRequested"));
    QCOMPARE(shell.fixture.mobile.navStage(), MobileAppController::Pane);
    QCOMPARE(shell.fixture.mobile.selectedPaneKey(), QStringLiteral("terminal:terminal-1"));
}

// A QGuiApplication is required (this loads and renders real QML), and the style
// must match what src/mobile/main.cpp installs or the pages would be measured
// against different control metrics than they ship with.
int main(int argc, char *argv[])
{
    QQuickStyle::setStyle(QStringLiteral("Material"));
    QGuiApplication app(argc, argv);
    TstMobileShell test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_mobileshell.moc"
