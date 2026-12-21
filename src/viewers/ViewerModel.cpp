#include "ViewerModel.h"

#include "CodeharbordClient.h"
#include "InternalUrlSchemeHandler.h"
#include "RpcTypes.h"
#include "ViewerHandlerRegistry.h"
#include "ViewerKinds.h"
#include "ViewerProfiles.h"

#include <QClipboard>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QPointer>
#include <QVariantMap>
#include <QUuid>
#include <QtWebEngineQuick/QQuickWebEngineProfile>
#include <algorithm>
#include <utility>

namespace ch {

namespace {

QString viewKindFor(ViewerResolution resolution)
{
    switch (resolution) {
    case ViewerResolution::DirectWebNavigation:
        return QStringLiteral("web");
    case ViewerResolution::InternalHtmlRenderer:
        return QStringLiteral("markdown");
    case ViewerResolution::TextEditor:
        return QStringLiteral("text");
    case ViewerResolution::ImageViewer:
        return QStringLiteral("image");
    case ViewerResolution::PdfViewer:
        return QStringLiteral("pdf");
    case ViewerResolution::DirectoryViewer:
        return QStringLiteral("directory");
    case ViewerResolution::Download:
    case ViewerResolution::Error:
        break;
    }
    // Download and Error both fall back to the binary view, which shows the
    // filename/path and a download action, not an editor or an external-open
    // action. This is the "unclaimed resource" disposition of SPEC 7.5.
    return QStringLiteral("binary");
}

QString extensionForFileUrl(const QUrl& url)
{
    if (url.scheme().compare(QLatin1String("file"), Qt::CaseInsensitive) != 0)
        return {};
    const QString path = url.path();
    if (path.endsWith(QLatin1Char('/')))
        return {};
    // qsizetype, not int: QString indices are qsizetype and `path.size() - 1`
    // below is compared against them.
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    const qsizetype dot = path.lastIndexOf(QLatin1Char('.'));
    if (dot <= slash + 1 || dot == path.size() - 1)
        return {};
    return ViewerKinds::normaliseExtension(path.mid(dot + 1));
}

// One remote directory entry on its way to the {name, kind} map QML consumes.
// Sorting these rather than the finished QVariantMaps keeps the comparator off
// QVariant::toMap() and QMap key lookups, which it would otherwise pay four
// times for every single comparison.
struct DirectoryEntry {
    QString name;
    QString kind;
};

// Directories first, then by name. The name comparison is case-insensitive with
// a case-sensitive tie-break, so two names differing only in case ("Readme" vs
// "readme") get a stable, reproducible order instead of whatever std::sort
// happens to produce for "equal" elements.
bool directoryEntryLess(const DirectoryEntry &a, const DirectoryEntry &b)
{
    const bool aDir = a.kind == QLatin1String("directory");
    const bool bDir = b.kind == QLatin1String("directory");
    if (aDir != bDir)
        return aDir;
    const int folded = a.name.compare(b.name, Qt::CaseInsensitive);
    if (folded != 0)
        return folded < 0;
    return a.name.compare(b.name, Qt::CaseSensitive) < 0;
}

} // namespace

ViewerModel::ViewerModel(CodeharbordClient *client, InternalUrlMap *map,
                         QObject *parent)
    : QObject(parent)
    , m_client(client)
    , m_map(map ? map : &InternalUrlMap::shared())
{
}

void ViewerModel::setProfiles(ViewerProfiles *profiles)
{
    // Handing back the very object we already own must not delete it out from
    // under the caller and leave a dangling pointer behind.
    if (profiles == m_profiles)
        return;
    if (m_ownsProfiles)
        delete m_profiles;
    m_profiles = profiles;
    if (profiles)
        m_externalStorageRoot = profiles->externalStorageRoot();
    m_ownsProfiles = false;
    wireProfileSignals();
}

void ViewerModel::setDefaultKinds(const QHash<QString, QString>& defaults)
{
    QHash<QString, QString> clean;
    for (auto it = defaults.cbegin(); it != defaults.cend(); ++it) {
        const QString extension = ViewerKinds::normaliseExtension(it.key());
        if (extension.isEmpty()
            || !ViewerKinds::canAssign(extension, it.value()))
            continue;
        clean.insert(extension, it.value());
    }
    if (clean == m_defaultKinds)
        return;
    m_defaultKinds = std::move(clean);
    ++m_viewKindsRevision;
    emit viewKindsRevisionChanged();
}

ViewerProfiles *ViewerModel::profiles()
{
    if (!m_profiles) {
        m_profiles = new ViewerProfiles(m_client, m_externalStorageRoot, this);
        m_ownsProfiles = true;
        wireProfileSignals();
    }
    return m_profiles;
}

void ViewerModel::wireProfileSignals()
{
    // Drop whatever the previous ViewerProfiles was connected through: a model
    // handed profiles A, then B (or nothing) must not keep forwarding A's
    // reports.
    disconnect(m_handlerConnection);
    if (!m_profiles)
        return;
    m_handlerConnection =
        connect(m_profiles->internalSchemeHandler(),
                &InternalUrlSchemeHandler::requestFailed, this,
                [this](const QUrl &internalUrl,
                       InternalUrlSchemeHandler::Failure,
                       const QString &message) {
                    emit internalResourceError(internalUrl, message);
                });
}

QStringList ViewerModel::validViewKindsForExtension(
    const QString& extension) const
{
    return ViewerKinds::assignableForExtension(extension);
}

QString ViewerModel::viewKind(const QUrl &url) const
{
    const QString extension = extensionForFileUrl(url);
    if (!extension.isEmpty()) {
        const QString configured = m_defaultKinds.value(extension);
        if (!configured.isEmpty())
            return configured;
    }
    return viewKindFor(ViewerHandlerRegistry::resolve(url));
}

QStringList ViewerModel::applicableViewKinds(const QUrl &url) const
{
    QStringList kinds = ViewerHandlerRegistry::applicableViewKinds(url);
    const QString extension = extensionForFileUrl(url);
    if (extension.isEmpty())
        return kinds;
    const QString configured = m_defaultKinds.value(extension);
    if (configured.isEmpty())
        return kinds;

    kinds.removeAll(configured);
    kinds.prepend(configured);
    return kinds;
}

bool ViewerModel::isValidApplicationScheme(const QString &scheme) const
{
    return ViewerHandlerRegistry::isValidApplicationScheme(scheme);
}

void ViewerModel::copyLinkAddress(const QUrl &url) const
{
    if (QClipboard *clipboard = QGuiApplication::clipboard())
        clipboard->setText(url.toString(QUrl::FullyEncoded));
}

bool ViewerModel::openWithApplication(const QString &scheme,
                                      const QString &remotePath) const
{
    const QUrl target = ViewerHandlerRegistry::applicationUrl(scheme, remotePath);
    if (!target.isValid())
        return false;
    // This is the ONLY client path that sends a remote-derived path to the
    // local desktop. applicationUrl() already made it a single escaped URL
    // path; QDesktopServices receives that URL object, never a shell command
    // or an interpolated command-line string.
    return QDesktopServices::openUrl(target);
}

QString ViewerModel::internalUrlFor(const QUrl &fileUrl)
{
    return m_map->internalUrlFor(fileUrl);
}

QUrl ViewerModel::fileUrlFor(const QString &internalUrl) const
{
    return m_map->fileUrlFor(internalUrl);
}

bool ViewerModel::retainInternalUrl(const QString &internalUrl)
{
    return m_map->retain(internalUrl);
}

void ViewerModel::releaseInternalUrl(const QString &internalUrl)
{
    m_map->release(internalUrl);
}

QQuickWebEngineProfile *ViewerModel::externalProfile()
{
    return profiles()->externalProfile();
}

QQuickWebEngineProfile *ViewerModel::internalProfile()
{
    return profiles()->internalProfile();
}

QString ViewerModel::newDirectoryRequestId() const
{
    return QUuid::createUuid().toString(QUuid::Id128);
}

void ViewerModel::listDirectory(const QString &path, const QString &requestId)
{
    if (!m_client) {
        emit directoryError(path, QStringLiteral("no remote client is connected"),
                            requestId);
        return;
    }

    const QJsonObject params{{QStringLiteral("path"), path}};
    QPointer<ViewerModel> guard(this);
    m_client->call(
        QString::fromLatin1(rpc::kMethodListDirectory), params,
        [guard, path, requestId](QJsonValue result, std::optional<RpcError> error) {
            if (!guard)
                return;
            if (error) {
                emit guard->directoryError(path, error->message, requestId);
                return;
            }
            const QJsonValue entriesValue =
                result.toObject().value(QStringLiteral("entries"));
            if (!entriesValue.isArray()) {
                emit guard->directoryError(
                    path,
                    QStringLiteral("reply carried no directory entries"),
                    requestId);
                return;
            }
            const QJsonArray array = entriesValue.toArray();
            QList<DirectoryEntry> parsed;
            parsed.reserve(array.size());
            for (const QJsonValue &value : array) {
                const QJsonObject entry = value.toObject();
                const QJsonValue name = entry.value(QStringLiteral("name"));
                const QJsonValue kind = entry.value(QStringLiteral("kind"));
                if (!value.isObject() || !name.isString() || !kind.isString()) {
                    emit guard->directoryError(
                        path,
                        QStringLiteral("reply carried a malformed directory entry"),
                        requestId);
                    return;
                }
                parsed.append(DirectoryEntry{name.toString(), kind.toString()});
            }
            // Server order is unspecified.
            std::sort(parsed.begin(), parsed.end(), directoryEntryLess);
            QVariantList entries;
            entries.reserve(parsed.size());
            for (const DirectoryEntry &entry : std::as_const(parsed)) {
                entries.push_back(QVariantMap{
                    {QStringLiteral("name"), entry.name},
                    {QStringLiteral("kind"), entry.kind},
                });
            }
            emit guard->directoryListed(path, entries, requestId);
        });
}

void ViewerModel::resolvePath(const QString &path, const QString &base)
{
    if (!m_client) {
        emit pathResolveError(path, base,
                              QStringLiteral("no remote client is connected"));
        return;
    }

    QJsonObject params{{QStringLiteral("path"), path}};
    // Omitted rather than sent empty: an empty `base` would resolve against the
    // filesystem root on the server side, and every path is inside THAT.
    if (!base.isEmpty())
        params.insert(QStringLiteral("base"), base);
    QPointer<ViewerModel> guard(this);
    m_client->call(
        QString::fromLatin1(rpc::kMethodResolvePath), params,
        [guard, path, base](QJsonValue result, std::optional<RpcError> error) {
            if (!guard)
                return;
            if (error) {
                emit guard->pathResolveError(path, base, error->message);
                return;
            }
            const QJsonObject obj = result.toObject();
            const QJsonValue inside =
                obj.value(QStringLiteral("insideRepositoryRoot"));
            // A server that did not answer the question is reported as a
            // FAILURE, never defaulted: toBool() on an absent value is false,
            // which would mark every file as outside the project.
            if (!inside.isBool()) {
                emit guard->pathResolveError(
                    path, base,
                    QStringLiteral("reply carried no insideRepositoryRoot flag"));
                return;
            }
            const QJsonValue resolvedPath =
                obj.value(QStringLiteral("path"));
            if (!resolvedPath.isString()) {
                emit guard->pathResolveError(
                    path, base,
                    QStringLiteral("reply carried no resolved path"));
                return;
            }
            emit guard->pathResolved(path, base, resolvedPath.toString(),
                                     inside.toBool());
        });
}

} // namespace ch
