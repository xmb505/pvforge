// Decode-side behaviour of the whole-frame workbench cache: every image that
// leaves lookup() must already be in the viewport's paint format, a hit must
// not write its own SQLite row, and a frame already in the memory LRU must be
// served without reading its file.  The end-to-end paths live in
// WorkbenchCacheStoreTests; these tests inspect the memory LRU and the index
// row directly.

#include "framecache/Store.h"
#include "workbench/Cache.h"
#include "workbench/MetaBuilder.h"
#include "workbench/tests/WorkbenchTestSupport.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using namespace pvf;
using namespace pvf::workbench::testsupport;

namespace {

struct Fixture
{
    QTemporaryDir root;
    model::Project project;
    workbench::Options options;
    workbench::FrameMeta vectorMeta;
    workbench::FrameMeta rasterMeta;
};

void setupFixture(Fixture& fixture)
{
    QVERIFY(fixture.root.isValid());
    assets::AssetStore assets(fixture.root.path());
    model::Entity entity = textEntity(QStringLiteral("e1"), 0, 100);
    fixture.project.entities.insert(entity.uuid, entity);
    fixture.options = metaOptions(fixture.project);
    const workbench::MetaBuilder builder(fixture.project, assets);
    fixture.vectorMeta = builder.build(1, QString(), fixture.options);
    fixture.rasterMeta = fixture.vectorMeta;
    fixture.rasterMeta.hasRaster = true;
}

// Second connection to the same index, used to read what the cache wrote.
qint64 storedLastAccess(const QString& directory, const QString& key)
{
    framecache::Options options;
    options.directory = directory;
    options.budgetBytes = 1LL << 40;
    options.extensions = {QStringLiteral("webp"), QStringLiteral("qoi")};
    framecache::Store reader(std::move(options));
    if (!reader.isValid())
        return -1;
    const auto record = reader.record(key);
    return record ? record->lastAccess : -1;
}

} // namespace

class WorkbenchCacheDecodeTests : public QObject
{
    Q_OBJECT

private slots:
    void qoiHitIsPremultiplied();
    void webpHitIsPremultiplied();
    void hitsDeferLastAccessWrites();
    void memoryHitDoesNotReadDisk();
};

void WorkbenchCacheDecodeTests::qoiHitIsPremultiplied()
{
    Fixture fixture;
    setupFixture(fixture);

    workbench::Cache cache(
        QDir(fixture.root.path()).filePath(QStringLiteral("cache")), QString(),
        fixture.options);
    QVERIFY2(cache.isValid(), qPrintable(cache.error()));
    QVERIFY(cache.store(1, fixture.vectorMeta, testImage(QSize(64, 36))));

    // The first read decodes, the second comes from the memory LRU; both are
    // what the viewport paints, so both must carry the paint format.
    bool hit = false;
    const QImage decoded = cache.lookup(1, fixture.vectorMeta, &hit);
    QVERIFY(hit);
    QCOMPARE(decoded.format(), QImage::Format_ARGB32_Premultiplied);
    QVERIFY(cache.stats().memoryFrames > 0);

    hit = false;
    const QImage cached = cache.lookup(1, fixture.vectorMeta, &hit);
    QVERIFY(hit);
    QCOMPARE(cached.format(), QImage::Format_ARGB32_Premultiplied);
}

void WorkbenchCacheDecodeTests::webpHitIsPremultiplied()
{
    Fixture fixture;
    setupFixture(fixture);

    workbench::Cache cache(
        QDir(fixture.root.path()).filePath(QStringLiteral("cache")), QString(),
        fixture.options);
    QVERIFY2(cache.isValid(), qPrintable(cache.error()));
    QVERIFY(cache.store(1, fixture.rasterMeta, testImage(QSize(64, 36))));

    bool hit = false;
    const QImage decoded = cache.lookup(1, fixture.rasterMeta, &hit);
    QVERIFY2(hit, "WebP frame was not readable (missing image plugin?)");
    QCOMPARE(decoded.format(), QImage::Format_ARGB32_Premultiplied);

    hit = false;
    const QImage cached = cache.lookup(1, fixture.rasterMeta, &hit);
    QVERIFY(hit);
    QCOMPARE(cached.format(), QImage::Format_ARGB32_Premultiplied);
}

void WorkbenchCacheDecodeTests::hitsDeferLastAccessWrites()
{
    Fixture fixture;
    setupFixture(fixture);

    workbench::Options tight = fixture.options;
    tight.memoryBudgetBytes = 1; // every hit decodes again, none is kept
    workbench::Cache cache(
        QDir(fixture.root.path()).filePath(QStringLiteral("cache")), QString(),
        tight);
    QVERIFY2(cache.isValid(), qPrintable(cache.error()));
    QVERIFY(cache.store(1, fixture.vectorMeta, testImage(QSize(64, 36))));

    const QString key = workbench::frameContentKey(fixture.vectorMeta);
    const QString directory = cache.directory();

    bool hit = false;
    QVERIFY(!cache.lookup(1, fixture.vectorMeta, &hit).isNull());
    QVERIFY(hit);

    // The hit is deferred, not lost: the index still has the row untouched.
    const qint64 before = storedLastAccess(directory, key);
    QVERIFY(before > 0);

    // A second hit alone must not add a row write; stats() flushes the pending
    // touches, which does move the clock.
    QVERIFY(!cache.lookup(1, fixture.vectorMeta, &hit).isNull());
    QVERIFY(hit);
    QCOMPARE(cache.stats().hits, quint64(2));
    QVERIFY(storedLastAccess(directory, key) > before);
}

// A frame that already sits in the memory LRU must be served without touching
// its file.  That is what makes "keep more frames decoded" (a bigger memory
// budget) and "decode ahead of the playhead" (a worker filling the LRU) able to
// remove the per-frame decode at all: tests/DecodeBench.cpp measures 2.0 ms for
// a decoded 720p QOI frame versus 0.02 ms for a resident one.
//
// The file is deleted between the two lookups on purpose.  lookup() reads the
// index first, so a resident frame still hits; a disk read would fail, drop the
// index row and report a miss, which is exactly the bug this pins.
void WorkbenchCacheDecodeTests::memoryHitDoesNotReadDisk()
{
    Fixture fixture;
    setupFixture(fixture);

    workbench::Cache cache(
        QDir(fixture.root.path()).filePath(QStringLiteral("cache")), QString(),
        fixture.options);
    QVERIFY2(cache.isValid(), qPrintable(cache.error()));
    QVERIFY(cache.store(1, fixture.vectorMeta, testImage(QSize(64, 36))));

    bool hit = false;
    const QImage decoded = cache.lookup(1, fixture.vectorMeta, &hit);
    QVERIFY(!decoded.isNull());
    QVERIFY(hit);
    QVERIFY(cache.stats().memoryFrames > 0);

    const QString path =
        contentPath(cache, fixture.vectorMeta, QStringLiteral("qoi"));
    QVERIFY(QFile::exists(path));
    QVERIFY(QFile::remove(path));

    hit = false;
    const QImage resident = cache.lookup(1, fixture.vectorMeta, &hit);
    QVERIFY2(hit, "a resident frame was re-read from disk");
    QCOMPARE(resident.size(), decoded.size());
    QCOMPARE(resident.format(), QImage::Format_ARGB32_Premultiplied);
    // The row survived, so no disk failure was handled on this lookup.
    QVERIFY(cache.matches(1, fixture.vectorMeta));
    QCOMPARE(cache.stats().hits, quint64(2));
    QCOMPARE(cache.stats().misses, quint64(0));
}

QTEST_MAIN(WorkbenchCacheDecodeTests)
#include "WorkbenchCacheDecodeTests.moc"