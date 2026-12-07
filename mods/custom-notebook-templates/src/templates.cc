#include "templates.h"

#include "fs_util.h"
#include "settings.h"

#include <QBuffer>
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <NickelHook.h>

#include <dlfcn.h>

namespace cnt {
namespace templates {
namespace {

char const kManifest[] =
    "/mnt/onboard/.kobo/iink/custom-notebook-templates/templates/templates.json";
char const kTemplateRoot[] =
    "/mnt/onboard/.kobo/iink/custom-notebook-templates/templates/";
char const kCondorSuffix[] = "_condor.png";
int const kMaximumCustomTemplates = 32;
int const kBackgroundWidth = 1404;
int const kBackgroundHeight = 1872;
char const kTemplateOverlayVersion[] = "template-overlay-v2";
char const kAgentBackgroundRoot[] =
    "/mnt/onboard/.kobo/iink/custom-notebook-templates/backgrounds/";
char const kAgentBackgroundPrefix[] = "Agent_";
int const kAgentBackgroundIdDigits = 12;
int const kMaximumAgentBackgrounds = 200;
qint64 const kMaximumAgentSourceBytes = 24 * 1024 * 1024;
qint64 const kMaximumAgentSourcePixels = 16 * 1000 * 1000;

// Binary Ninja image addresses minus its 0x10000 analysis base.
uintptr_t const kBackgroundOptionsVma = 0x78c9c;
uintptr_t const kRendererMapVma = 0xa8b54;
int const kExpectedBuiltinMapSize = 36;

// Kobo composites the page template above the live pen layer: every built-in
// *_condor.png paper is transparent except for its line work, so fresh ink
// stays visible through the paper while writing. A fully opaque user PNG
// (white background baked in) hides new strokes until the next full page
// render. Recreate the built-in contract for automatic templates: a source
// with no real transparency is converted so white becomes transparent paper
// and darkness becomes black at matching opacity. Composited over the white
// page this is pixel-identical to the source. A source that already carries
// transparency is copied verbatim, exactly as before.
bool syncTemplateOverlay(QString const& sourcePath, QString* condorPath) {
    QString destination = sourcePath;
    destination.chop(4);
    destination.append(QLatin1String(kCondorSuffix));
    *condorPath = destination;

    if (fs_util::generatedPngIsFresh(
            sourcePath, destination, kTemplateOverlayVersion)) {
        return true;
    }

    QImage page;
    if (!page.load(sourcePath, "PNG"))
        return false;
    if (page.width() != kBackgroundWidth || page.height() != kBackgroundHeight)
        return false;

    QImage overlay = page.convertToFormat(QImage::Format_ARGB32);
    if (overlay.isNull())
        return false;

    if (page.hasAlphaChannel()) {
        for (int y = 0; y < overlay.height(); ++y) {
            QRgb const* const row =
                reinterpret_cast<QRgb const*>(overlay.constScanLine(y));
            for (int x = 0; x < overlay.width(); ++x) {
                if (qAlpha(row[x]) != 255) {
                    if (!fs_util::syncCondorVariant(
                            sourcePath, condorPath)) {
                        return false;
                    }
                    if (!fs_util::rememberGeneratedPng(
                            sourcePath,
                            *condorPath,
                            kTemplateOverlayVersion)) {
                        trace("asset-cache: transparent template stamp unavailable");
                    }
                    return true;
                }
            }
        }
    }

    for (int y = 0; y < overlay.height(); ++y) {
        QRgb* const row = reinterpret_cast<QRgb*>(overlay.scanLine(y));
        for (int x = 0; x < overlay.width(); ++x)
            row[x] = qRgba(0, 0, 0, 255 - qGray(row[x]));
    }

    QByteArray encoded;
    QBuffer buffer(&encoded);
    if (!buffer.open(QIODevice::WriteOnly) || !overlay.save(&buffer, "PNG"))
        return false;
    buffer.close();
    if (!fs_util::writeBytesIfChanged(destination, encoded))
        return false;
    if (!fs_util::rememberGeneratedPng(
            sourcePath, destination, kTemplateOverlayVersion)) {
        trace("asset-cache: template overlay stamp unavailable");
    }
    return true;
}

} // namespace

bool locateRendererMap(
        void* backgroundOptionsOriginal,
        QMap<QString, QString>*& rendererMap,
        uintptr_t& iinknoteBase) {
    Dl_info image = {};

    if (!backgroundOptionsOriginal
            || !dladdr(backgroundOptionsOriginal, &image)
            || !image.dli_fbase) {
        trace("renderer map: could not locate libiinknote");
        nh_log("could not locate libiinknote image base");
        return false;
    }

    uintptr_t const base = reinterpret_cast<uintptr_t>(image.dli_fbase);
    uintptr_t const function =
        reinterpret_cast<uintptr_t>(backgroundOptionsOriginal) & ~uintptr_t(1);
    if (function - base != kBackgroundOptionsVma) {
        trace("renderer map: backgroundOptions VMA mismatch");
        nh_log("unsupported libiinknote: backgroundOptions offset is 0x%lx, expected 0x%lx",
            static_cast<unsigned long>(function - base),
            static_cast<unsigned long>(kBackgroundOptionsVma));
        return false;
    }

    rendererMap = reinterpret_cast<QMap<QString, QString>*>(
        base + kRendererMapVma);
    if (rendererMap->size() != kExpectedBuiltinMapSize) {
        trace("renderer map: built-in count mismatch");
        nh_log("unsupported libiinknote: renderer map has %d entries, expected %d",
            rendererMap->size(), kExpectedBuiltinMapSize);
        rendererMap = nullptr;
        return false;
    }
    iinknoteBase = base;
    trace("renderer map: verified");
    return true;
}

bool loadManifest(
        QMap<QString, QString>& rendererMap,
        TemplateRuntimeState& state) {
    QFile file;
    file.setFileName(QLatin1String(kManifest));
    if (!file.exists()) {
        trace("manifest: not found");
        nh_log("manifest not found at %s; no custom templates loaded", kManifest);
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        trace("manifest: open failed");
        nh_log("could not open manifest at %s", kManifest);
        return false;
    }

    QByteArray const raw = file.readAll();
    file.close();

    QJsonParseError parseError;
    QJsonDocument const document = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        trace("manifest: invalid JSON");
        nh_log("invalid manifest JSON: %s", qPrintable(parseError.errorString()));
        return false;
    }

    QJsonArray const entries =
        document.object().value(QLatin1String("templates")).toArray();
    if (entries.size() > kMaximumCustomTemplates) {
        trace("manifest: too many entries");
        nh_log("manifest has %d entries; maximum is %d",
            entries.size(), kMaximumCustomTemplates);
        return false;
    }

    QVector<CustomTemplate> parsed;
    QMap<QString, bool> seen;
    for (int i = 0; i < entries.size(); ++i) {
        QJsonObject const item = entries.at(i).toObject();
        QString const id = item.value(QLatin1String("id")).toString();
        QString const label = item.value(QLatin1String("label")).toString();
        QString const icon = item.value(QLatin1String("icon")).toString();
        QString const background =
            item.value(QLatin1String("background")).toString();

        if (!fs_util::safeId(id) || label.isEmpty() || label.size() > 64) {
            trace("manifest: invalid id or label");
            nh_log("manifest entry %d has an invalid id or label", i);
            return false;
        }
        if (seen.contains(id) || rendererMap.contains(id)) {
            trace("manifest: identifier collision");
            nh_log("manifest entry %d collides with template id '%s'", i, qPrintable(id));
            return false;
        }
        if (!fs_util::safeTemplatePath(icon)
                || !icon.endsWith(QLatin1String(".png"))) {
            trace("manifest: invalid icon");
            nh_log("manifest entry %d has an invalid or missing icon", i);
            return false;
        }
        if (!fs_util::safeTemplatePath(background)
                || !background.endsWith(QLatin1String(kCondorSuffix))) {
            trace("manifest: invalid background");
            nh_log("manifest entry %d needs an existing *_condor.png background", i);
            return false;
        }

        QString backgroundBase = background;
        backgroundBase.chop(static_cast<int>(sizeof(kCondorSuffix) - 1));
        backgroundBase.append(QLatin1String(".png"));

        CustomTemplate value = {id, label, icon, backgroundBase};
        parsed.append(value);
        seen.insert(id, true);
    }

    for (int i = 0; i < parsed.size(); ++i) {
        CustomTemplate const& value = parsed.at(i);
        rendererMap.insert(value.id, value.backgroundBase);
        state.customTemplates.append(value);
    }
    trace(QLatin1String("manifest: loaded templates count=")
        + QString::number(parsed.size()));
    nh_log("loaded %d custom notebook templates from manifest", parsed.size());
    return true;
}

bool agentBackgroundId(QString const& id) {
    int const prefix = static_cast<int>(sizeof(kAgentBackgroundPrefix) - 1);
    if (id.size() != prefix + kAgentBackgroundIdDigits
            || !id.startsWith(QLatin1String(kAgentBackgroundPrefix))) {
        return false;
    }
    for (int i = prefix; i < id.size(); ++i) {
        ushort const c = id.at(i).unicode();
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

namespace {

// The renderer map holds a base path; Kobo inserts "_condor" before ".png"
// when it loads the paper. Only that device copy exists on disk.
QString agentBackgroundBasePath(QString const& id) {
    return QLatin1String(kAgentBackgroundRoot) + id + QLatin1String(".png");
}

QString agentBackgroundFilePath(QString const& id) {
    return QLatin1String(kAgentBackgroundRoot) + id
        + QLatin1String(kCondorSuffix);
}

QString condorVariantPath(QString const& basePath) {
    if (!basePath.endsWith(QLatin1String(".png"), Qt::CaseInsensitive))
        return QString();
    QString path = basePath;
    path.chop(4);
    path.append(QLatin1String(kCondorSuffix));
    return path;
}

// Loads `baseBackgroundId` (a built-in Qt resource paper, a custom template,
// or an existing agent image) into the 1404 x 1872 black-alpha overlay so an
// added image composites cleanly over the page's current background.
void loadBaseOverlay(
        QMap<QString, QString> const& rendererMap,
        QString const& baseBackgroundId,
        QImage* overlay) {
    overlay->fill(qRgba(0, 0, 0, 0));
    if (baseBackgroundId.isEmpty()
            || baseBackgroundId == QLatin1String("None")) {
        return;
    }
    QString path;
    bool const legacyLines = baseBackgroundId == QLatin1String("Lines");
    if (legacyLines) {
        path = QLatin1String(":/images/mynotes/line_background.png");
    } else {
        QString const basePath = rendererMap.value(baseBackgroundId);
        if (basePath.isEmpty())
            return;
        path = condorVariantPath(basePath);
        if (path.isEmpty() || !QFile::exists(path))
            path = basePath;
    }
    QImageReader reader(path);
    QImage base = reader.read();
    if (base.isNull() || base.width() < 1 || base.height() < 1)
        return;
    base = base.convertToFormat(QImage::Format_ARGB32);
    if (base.isNull())
        return;
    int const bw = base.width();
    int const bh = base.height();
    int const startX = legacyLines ? 80 : 0;
    for (int y = 0; y < overlay->height(); ++y) {
        QRgb const* const srcRow =
            reinterpret_cast<QRgb const*>(base.constScanLine(y % bh));
        QRgb* const dstRow = reinterpret_cast<QRgb*>(overlay->scanLine(y));
        for (int x = startX; x < overlay->width(); ++x) {
            QRgb const px = srcRow[x % bw];
            int const a = qAlpha(px);
            if (a == 0)
                continue;
            int const gray = (qGray(px) * a + 255 * (255 - a)) / 255;
            dstRow[x] = qRgba(0, 0, 0, 255 - gray);
        }
    }
}

} // namespace

int loadAgentBackgrounds(QMap<QString, QString>& rendererMap) {
    QDir directory(QString::fromLatin1(kAgentBackgroundRoot));
    if (!directory.exists())
        return 0;
    QStringList const names = directory.entryList(
        QStringList() << QLatin1String("Agent_*_condor.png"),
        QDir::Files | QDir::NoSymLinks, QDir::Name);
    int loaded = 0;
    for (int i = 0; i < names.size() && loaded < kMaximumAgentBackgrounds; ++i) {
        QString id = names.at(i);
        id.chop(static_cast<int>(sizeof(kCondorSuffix) - 1));
        if (!agentBackgroundId(id) || rendererMap.contains(id))
            continue;
        rendererMap.insert(id, agentBackgroundBasePath(id));
        ++loaded;
    }
    trace(QLatin1String("agent-backgrounds: loaded count=")
        + QString::number(loaded));
    return loaded;
}

bool installAgentImage(
        QMap<QString, QString>& rendererMap,
        QString const& sourcePath,
        QString const& id,
        QString const& baseBackgroundId,
        QString const& fit,
        QRect const& box,
        QString const& blend,
        QString* error) {
    if (!agentBackgroundId(id)) {
        *error = QLatin1String("bad image id");
        return false;
    }
    bool const cover = fit == QLatin1String("cover");
    bool const stretch = fit == QLatin1String("stretch");
    if (!cover && !stretch && fit != QLatin1String("contain")) {
        *error = QLatin1String("fit must be contain, cover or stretch");
        return false;
    }
    bool const multiply = blend == QLatin1String("multiply");
    if (!multiply && blend != QLatin1String("over")) {
        *error = QLatin1String("blend must be over or multiply");
        return false;
    }
    QRect const pageBounds(0, 0, kBackgroundWidth, kBackgroundHeight);
    if (box.width() < 1 || box.height() < 1
            || box.x() < 0 || box.y() < 0
            || box.x() + box.width() > kBackgroundWidth
            || box.y() + box.height() > kBackgroundHeight) {
        *error = QLatin1String("box must lie inside 1404x1872");
        return false;
    }
    QFileInfo const source(sourcePath);
    if (!source.isFile() || source.size() <= 0
            || source.size() > kMaximumAgentSourceBytes) {
        *error = QLatin1String("image missing or larger than 24 MB");
        return false;
    }

    QImageReader reader(sourcePath);
    reader.setDecideFormatFromContent(true);
    QSize const natural = reader.size();
    if (!natural.isValid() || natural.width() < 1 || natural.height() < 1
            || static_cast<qint64>(natural.width()) * natural.height()
                > kMaximumAgentSourcePixels) {
        *error = QLatin1String(
            "not a readable PNG or JPEG, or more than 16 megapixels");
        return false;
    }
    QSize scaled = natural;
    scaled.scale(box.size(), stretch ? Qt::IgnoreAspectRatio
        : cover ? Qt::KeepAspectRatioByExpanding : Qt::KeepAspectRatio);
    // The decoder scales while it reads (cheap for JPEG); a second smooth
    // pass below settles the exact size.
    reader.setScaledSize(scaled);
    QImage picture = reader.read();
    if (picture.isNull()) {
        *error = QLatin1String("image could not be decoded: ")
            + reader.errorString();
        return false;
    }
    if (picture.size() != scaled) {
        picture = picture.scaled(
            scaled, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    picture = picture.convertToFormat(QImage::Format_ARGB32);
    if (picture.isNull()) {
        *error = QLatin1String("out of memory");
        return false;
    }

    // Same contract as the built-in papers (see syncTemplateOverlay): the
    // paper is drawn above live ink, so white must be transparent and
    // darkness black at matching opacity. Start from the page's current
    // background so template lines/dots remain intact around (and, for
    // transparent pixels or multiply blend, behind) the added image.
    QImage overlay(pageBounds.size(), QImage::Format_ARGB32);
    if (overlay.isNull()) {
        *error = QLatin1String("out of memory");
        return false;
    }
    loadBaseOverlay(rendererMap, baseBackgroundId, &overlay);

    int const left = box.x() + (box.width() - picture.width()) / 2;
    int const top = box.y() + (box.height() - picture.height()) / 2;
    int const yEnd = box.y() + box.height();
    int const xEnd = box.x() + box.width();
    for (int y = box.y(); y < yEnd; ++y) {
        int const sy = y - top;
        if (sy < 0 || sy >= picture.height())
            continue;
        QRgb const* const from =
            reinterpret_cast<QRgb const*>(picture.constScanLine(sy));
        QRgb* const to = reinterpret_cast<QRgb*>(overlay.scanLine(y));
        for (int x = box.x(); x < xEnd; ++x) {
            int const sx = x - left;
            if (sx < 0 || sx >= picture.width())
                continue;
            int const srcA = qAlpha(from[sx]);
            int const srcDark = 255 - qGray(from[sx]);
            int const baseDark = qAlpha(to[x]);
            int outDark;
            if (multiply) {
                int const imgDark = (srcDark * srcA) / 255;
                outDark = 255 - ((255 - baseDark) * (255 - imgDark)) / 255;
            } else {
                outDark = (srcDark * srcA + baseDark * (255 - srcA)) / 255;
            }
            to[x] = qRgba(0, 0, 0, outDark);
        }
    }

    QByteArray encoded;
    QBuffer buffer(&encoded);
    if (!buffer.open(QIODevice::WriteOnly) || !overlay.save(&buffer, "PNG")) {
        *error = QLatin1String("could not encode the page image");
        return false;
    }
    buffer.close();
    if (!QDir().mkpath(QLatin1String(kAgentBackgroundRoot))) {
        *error = QLatin1String("could not create the backgrounds folder");
        return false;
    }
    if (!rendererMap.contains(id)) {
        int stored = 0;
        for (QMap<QString, QString>::const_iterator it = rendererMap.constBegin();
                it != rendererMap.constEnd(); ++it) {
            if (agentBackgroundId(it.key()))
                ++stored;
        }
        if (stored >= kMaximumAgentBackgrounds) {
            *error = QLatin1String("200 backgrounds are stored already");
            return false;
        }
    }
    if (!fs_util::writeBytesIfChanged(agentBackgroundFilePath(id), encoded)) {
        *error = QLatin1String("could not write the page image");
        return false;
    }
    rendererMap.insert(id, agentBackgroundBasePath(id));
    trace(QLatin1String("agent-backgrounds: installed ") + id
        + QLatin1String(" base=") + baseBackgroundId
        + QLatin1String(" bytes=") + QString::number(encoded.size()));
    return true;
}

void loadAutomaticTemplates(
        QMap<QString, QString>& rendererMap,
        TemplateRuntimeState& state) {
    QDir directory(QString::fromLatin1(kTemplateRoot));
    QFileInfoList const files = directory.entryInfoList(
        QStringList() << QLatin1String("*.png"),
        QDir::Files | QDir::NoSymLinks,
        QDir::Name | QDir::IgnoreCase);
    int loadedCount = 0;

    for (int i = 0; i < files.size(); ++i) {
        if (state.customTemplates.size() >= kMaximumCustomTemplates) {
            trace("automatic: template limit reached");
            break;
        }

        QFileInfo const& info = files.at(i);
        if (info.fileName().compare(
                QLatin1String("pinned-sleep-page.png"),
                Qt::CaseInsensitive) == 0) {
            continue;
        }
        if (!fs_util::automaticSource(info))
            continue;

        QString const sourcePath = info.absoluteFilePath();
        if (!fs_util::hasPngSignature(sourcePath)) {
            trace("automatic: invalid PNG skipped");
            nh_log("automatic template '%s' does not have a PNG signature",
                qPrintable(info.fileName()));
            continue;
        }

        QString label = info.completeBaseName();
        label.replace(QLatin1Char('_'), QLatin1Char(' '));
        label.replace(QLatin1Char('-'), QLatin1Char(' '));
        label = label.simplified().left(64);
        if (label.isEmpty())
            continue;

        uint32_t const hash = fs_util::stableFilenameHash(info.fileName().toUtf8());
        QString const id = QString::fromLatin1("Custom_Auto_%1")
            .arg(hash, 8, 16, QLatin1Char('0'));
        if (rendererMap.contains(id)) {
            trace("automatic: identifier collision skipped");
            continue;
        }

        QString iconPath;
        if (!fs_util::createPickerIcon(sourcePath, &iconPath)) {
            trace("automatic: could not generate picker icon");
            nh_log("automatic template '%s' must be a readable %d x %d PNG",
                qPrintable(info.fileName()), kBackgroundWidth, kBackgroundHeight);
            continue;
        }

        QString condorPath;
        if (!syncTemplateOverlay(sourcePath, &condorPath)) {
            trace("automatic: could not prepare renderer copy");
            nh_log("could not create renderer copy '%s'", qPrintable(condorPath));
            continue;
        }

        rendererMap.insert(id, sourcePath);
        state.customTemplates.append(
            CustomTemplate{id, label, iconPath, sourcePath});
        ++loadedCount;
    }
    trace(QLatin1String("automatic: loaded templates count=")
        + QString::number(loadedCount));
    nh_log("automatically loaded %d notebook templates", loadedCount);
}

} // namespace templates
} // namespace cnt
