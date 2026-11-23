#include "workbench/Cache.h"

#include "framecache/ImageLru.h"
#include "framecache/LegacyImport.h"
#include "framecache/Store.h"
#include "perf/FrameProfiler.h"
#include "workbench/Qoi.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QImageReader>
#include <QImageWriter>
#include <QSet>

#include <utility>

namespace pvf::workbench {
namespace {

constexpr int kWebpQuality = 80;

// A hit used to run its own SQLite UPDATE (Store::touch -> upsertRow).  While
// playback re-reads the same handful of frames every tick that is one write
// per hit, i.e. per painted frame.  Keep at most this many hit keys pending and
// write them once per this many hits instead.
constexpr int kMaxPendingTouches = 64;
constexpr int kTouchesPerFlush = 32;

const QString kQoiCodec = QStringLiteral("qoi");
const QString kWebpCodec = QStringLiteral("webp");

QString normalizedCodec(const QString& codec)
{
    return codec == kQoiCodec ? kQoiCodec : kWebpCodec;
}

QString sha1Hex(const QByteArray& bytes)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
}

// Options-only directory key.  Project fps/size/background are part of
// FrameMeta, so a project change still invalidates every frame even when the
// directories are shared.
QString directorySignature(const Options& options)
{
    QByteArray payload;
    QDataStream out(&payload, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_6_0);
    out << quint32(1) << options.rendererVersion << qint32(options.scalePercent)
        << qint32(options.expandPercent)
        << quint8(options.transparentOutsideCanvas ? 1 : 0)
        << options.targetSize << options.chromeVersion;
    return QStringLiteral("wb1-") + sha1Hex(payload);
}

QString safeComponent(QString value)
{
    if (value.isEmpty())
        return QStringLiteral("nocamera");
    for (QChar& character : value)
    {
        if (!character.isLetterOrNumber() && character != QLatin1Char('.')
            && character != QLatin1Char('_') && character != QLatin1Char('-'))
            character = QLatin1Char('_');
    }
    if (value == QLatin1String(".") || value == QLatin1String(".."))
        value.prepend(QLatin1Char('_'));
    return value;
}

QByteArray encodeWebp(const QImage& image)
{
    QByteArray data;
    QBuffer buffer(&data);
    if (!buffer.open(QIODevice::WriteOnly))
        return {};

    QImageWriter writer(&buffer, QByteArrayLiteral("webp"));
    writer.setQuality(kWebpQuality);
    if (!writer.write(image))
        return {};
    buffer.close();
    return data;
}

QByteArray encodeFrame(const QImage& image, const QString& codec)
{
    perf::Scope encodeScope(codec == kQoiCodec ? "缓存编码/QOI"
                                               : "缓存编码/WebP",
                            perf::Category::Encode);
    return codec == kQoiCodec ? encodeQoi(image) : encodeWebp(image);
}

// Every decoded frame enters the memory LRU in the format the viewport paints
// with (SmoothPixmapTransform, scaled to the widget) and the rendered misses
// are stored in.  QOI hands back straight RGBA8888 and libwebp gives BGR/RGB
// variants; leaving them alone made Qt convert pixel by pixel on every paint.
// QOI files are untouched: this is a decode-side conversion only.
QImage decodeFrame(const QString& path, const QString& codec)
{
    perf::Scope decodeScope(codec == kQoiCodec ? "缓存解码/QOI"
                                               : "缓存解码/WebP",
                            perf::Category::Decode);
    QImage image;
    if (codec == kQoiCodec)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        image = decodeQoi(file.readAll());
    }
    else
    {
        QImageReader reader(path, QByteArrayLiteral("webp"));
        reader.setAutoTransform(false);
        image = reader.read();
    }

    if (image.isNull()
        || image.format() == QImage::Format_ARGB32_Premultiplied)
        return image;
    perf::Scope formatScope("缓存解码/格式转换", perf::Category::Decode);
    return image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
}

} // namespace

QString frameContentKey(const FrameMeta& meta)
{
    const QByteArray digest =
        meta.sha1.isEmpty()
            ? QCryptographicHash::hash(meta.bytes, QCryptographicHash::Sha1)
            : meta.sha1;
    return QString::fromLatin1(digest.toHex());
}

struct Cache::Impl
{
    QString directory;
    Options options;
    QString error;
    bool valid = false;

    std::unique_ptr<framecache::Store> store;
    framecache::ImageLru memory{0};
    // Frame number -> content key learned by store()/lookup().  The index
    // itself only knows content keys, so this map powers cachedFrames() and
    // disappears with the process (a reopened cache proves hits via matches()).
    QHash<int, QString> frameToKey;

    // Deferred last-access writes for hit records (see kMaxPendingTouches).
    QSet<QString> pendingTouches;
    int touchesSinceFlush = 0;

    void flushTouches();
    void noteTouch(const QString& key);
};

void Cache::Impl::flushTouches()
{
    touchesSinceFlush = 0;
    if (pendingTouches.isEmpty() || !store || !store->isValid())
        return;
    perf::Scope touchScope("缓存访问时间", perf::Category::Sqlite);
    const QSet<QString> keys = std::exchange(pendingTouches, {});
    for (const QString& key : keys)
        store->touch(key);
}

void Cache::Impl::noteTouch(const QString& key)
{
    pendingTouches.insert(key);
    ++touchesSinceFlush;
    if (pendingTouches.size() >= kMaxPendingTouches
        || touchesSinceFlush >= kTouchesPerFlush)
        flushTouches();
}

Cache::Cache(QString root, QString cameraKey, Options options, QObject* parent)
    : QObject(parent)
    , d(std::make_unique<Impl>())
{
    d->options = options;

    if (root.isEmpty())
    {
        d->error = QStringLiteral("cache root is empty");
        return;
    }

    d->directory =
        QDir(QDir(root).absolutePath())
            .filePath(directorySignature(options) + QLatin1Char('/')
                      + safeComponent(cameraKey));
    if (!QDir().mkpath(d->directory))
    {
        d->error = QStringLiteral("cannot create cache directory: %1")
                       .arg(d->directory);
        return;
    }

    // Pre-framecache caches kept their rows in a "frames" table.  Import them
    // explicitly; a failed import must abort the open so the orphan sweep
    // cannot delete frames whose metadata never made it into frame_entries.
    const framecache::LegacyImportResult imported =
        framecache::importLegacyIndex(d->directory, {QStringLiteral("frames")});
    if (!imported.ok())
    {
        d->error = imported.error;
        return;
    }

    framecache::Options storeOptions;
    storeOptions.directory = d->directory;
    storeOptions.budgetBytes = options.diskBudgetBytes;
    storeOptions.extensions = {kWebpCodec, kQoiCodec};

    d->store = std::make_unique<framecache::Store>(std::move(storeOptions));
    if (!d->store->isValid())
    {
        d->error = d->store->error();
        return;
    }

    // The old in-process LRU was created with the configured budget and then
    // evicted on every insert; keeping the same call order preserves the
    // "too small for one frame" behaviour (stats.memoryFrames == 0).
    d->memory.setBudgetBytes(options.memoryBudgetBytes);
    d->valid = true;
}

Cache::~Cache() = default;

bool Cache::isValid() const
{
    return d->valid;
}

QString Cache::error() const
{
    return d->error;
}

QString Cache::directory() const
{
    return d->directory;
}

QSize Cache::imageSize() const
{
    return d->options.targetSize;
}

// Decoding stays on the calling (UI) thread on purpose.  Measured with
// tests/DecodeBench.cpp at 1280x720: a QOI hit costs 2.0 ms of codec work,
// 0.03 ms of file read and 0.11 ms of format conversion; a WebP hit costs
// 2.2 + 0.33 ms.  Playback is paced by PlaybackController's 1000/fps timer
// (33 ms at 30 fps) while a painted frame costs ~5 ms, so a decode worker
// lowers UI-thread CPU but leaves the frame rate on the timer.  Revisit when a
// painted frame approaches the pacing interval (4K, raster/HTML-heavy, solver);
// cheaper wins until then are a memory budget that holds the playing sequence
// (a resident frame is served in ~0.02 ms) and a faster decoder.
QImage Cache::lookup(int frame, const FrameMeta& current, bool* hit)
{
    if (hit)
        *hit = false;
    if (!d->store || !d->valid)
    {
        if (d->store)
            d->store->noteMiss();
        return {};
    }

    const QString key = frameContentKey(current);
    const auto record = d->store->record(key);
    if (!record)
    {
        d->store->noteMiss();
        return {};
    }

    const FrameMeta stored{record->payload, record->tag};
    if (!stored.equals(current))
    {
        // Same SHA-1 but different bytes: a theoretical collision, never a
        // hit.  The old image deliberately stays on disk.
        d->store->noteMiss();
        return {};
    }

    // A hit means the content key matched, so the row will not move; its
    // last-access write is safe to defer (see kMaxPendingTouches).
    if (const std::optional<QImage> memory = d->memory.get(key))
    {
        d->noteTouch(key);
        d->store->noteHit();
        d->frameToKey.insert(frame, key);
        if (hit)
            *hit = true;
        return *memory;
    }

    const QImage image =
        decodeFrame(d->store->pathFor(*record), record->codec);
    if (image.isNull())
    {
        // The index still matched but the file is gone/corrupt; drop the row
        // and every frame that pointed at it.
        d->store->remove(key, true);
        for (auto it = d->frameToKey.begin(); it != d->frameToKey.end();)
        {
            if (it.value() == key)
                it = d->frameToKey.erase(it);
            else
                ++it;
        }
        d->store->noteMiss();
        return {};
    }

    d->noteTouch(key);
    d->memory.put(key, image);
    d->store->noteHit();
    d->frameToKey.insert(frame, key);
    if (hit)
        *hit = true;
    return image;
}

EncodedFrame Cache::encode(const QImage& image, const QSize& targetSize,
                           bool hasRaster)
{
    EncodedFrame result;
    result.codec = hasRaster ? kWebpCodec : kQoiCodec;
    if (image.isNull())
        return result;

    QImage scaled = image;
    if (targetSize.isValid() && scaled.size() != targetSize)
    {
        perf::Scope scaleScope("缓存缩放", perf::Category::Other);
        scaled = scaled.scaled(targetSize, Qt::IgnoreAspectRatio,
                               Qt::SmoothTransformation);
    }
    if (scaled.isNull())
        return result;

    result.image = scaled;
    result.bytes = encodeFrame(scaled, result.codec);
    return result;
}

bool Cache::store(int frame, const FrameMeta& meta, const QImage& image,
                  QString* error)
{
    auto fail = [&](const QString& message) {
        d->error = message;
        if (error)
            *error = message;
        return false;
    };

    if (!d->valid)
        return fail(d->error.isEmpty() ? QStringLiteral("cache is not valid")
                                       : d->error);
    if (image.isNull())
        return fail(QStringLiteral("cannot store a null image"));

    const EncodedFrame encoded =
        encode(image, d->options.targetSize, meta.hasRaster);
    if (encoded.bytes.isEmpty())
        return fail(encoded.codec == kQoiCodec
                        ? QStringLiteral("QOI encoding failed")
                        : QStringLiteral("WebP encoding failed"));
    return storeEncoded(frame, meta, encoded, error);
}

bool Cache::storeEncoded(int frame, const FrameMeta& meta,
                         const EncodedFrame& encoded, QString* error)
{
    auto fail = [&](const QString& message) {
        d->error = message;
        if (error)
            *error = message;
        return false;
    };

    if (!d->valid)
        return fail(d->error.isEmpty() ? QStringLiteral("cache is not valid")
                                       : d->error);
    if (encoded.bytes.isEmpty())
        return fail(QStringLiteral("cannot store empty encoded bytes"));

    const QString codec = normalizedCodec(encoded.codec);
    const QString key = frameContentKey(meta);

    framecache::Record record;
    record.key = key;
    record.codec = codec;
    record.payload = meta.bytes;
    record.tag = meta.sha1;

    {
        perf::Scope diskScope("缓存写盘", perf::Category::Disk);
        if (!d->store->put(record, encoded.bytes, error))
        {
            d->error = d->store->error();
            if (error && error->isEmpty())
                *error = d->error;
            return false;
        }
    }

    // The pending touches were last-access updates; write them before the put
    // so a sweep inside put() cannot rank them by a stale clock.
    d->flushTouches();
    d->memory.put(key, encoded.image);
    d->frameToKey.insert(frame, key);
    perf::FrameProfiler::instance().noteCacheStore(codec == kWebpCodec);
    return true;
}

bool Cache::matches(int frame, const FrameMeta& current) const
{
    Q_UNUSED(frame);
    if (!d->valid || !d->store)
        return false;
    const auto record = d->store->record(frameContentKey(current));
    if (!record)
        return false;
    return FrameMeta{record->payload, record->tag}.equals(current);
}

QSet<int> Cache::cachedFrames() const
{
    QSet<int> frames;
    if (!d->valid || !d->store)
        return frames;
    const QHash<QString, framecache::Record>& records = d->store->records();
    for (auto it = d->frameToKey.cbegin(); it != d->frameToKey.cend(); ++it)
    {
        // The shared disk LRU may have evicted the content since the frame was
        // learned; a stale mapping must not claim the frame is still cached.
        if (records.contains(it.value()))
            frames.insert(it.key());
    }
    return frames;
}

CacheStats Cache::stats() const
{
    d->flushTouches();
    CacheStats result;
    result.budgetBytes = d->options.diskBudgetBytes;
    if (d->store)
    {
        const framecache::Stats stats = d->store->stats();
        result.diskBytes = stats.diskBytes;
        result.budgetBytes = stats.budgetBytes;
        result.entries = stats.entries;
        result.hits = stats.hits;
        result.misses = stats.misses;
        result.stores = stats.stores;
        result.evictions = stats.evictions;
    }
    result.memoryFrames = d->memory.entryCount();
    return result;
}

void Cache::clear()
{
    if (!d->valid || !d->store)
        return;
    d->pendingTouches.clear();
    d->touchesSinceFlush = 0;
    d->store->clear();
    d->memory.clear();
    d->frameToKey.clear();
}

} // namespace pvf::workbench
