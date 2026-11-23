// Manual decode benchmark for the whole-frame workbench cache.
//
// Run it (Release, offscreen) to re-measure the numbers behind the decision to
// keep Cache::lookup() decoding on the UI thread:
//
//   cmake -S . -B build/perf -GNinja -DCMAKE_BUILD_TYPE=Release \
//         -DBUILD_TESTING=ON -DPVFORGE_BUILD_SELF_TESTS=OFF
//   cmake --build build/perf --target pvf_workbench_decode_bench
//   QT_QPA_PLATFORM=offscreen ./build/perf/src/workbench/pvf_workbench_decode_bench
//
// It is not a CTest case: it prints a timing table (stdout is its output) and
// asserts nothing, because a wall-clock threshold would be flaky on a shared
// machine.  Each section answers one question:
//   [store]    what one encode costs (QOI vector / WebP raster)
//   [lookup]   what one sequential-playback hit costs with a cold and a warm
//              memory LRU, i.e. decode versus memory-served
//   [micro]    how that lookup time splits into index, file read, codec decode
//              and the format conversion
//   [prefetch] what a decode-ahead worker would move off the UI thread and
//              whether the 30 fps pacing timer leaves it any room to help
//   [meta]     what building the frame meta for lookahead frames would cost

#include "framecache/ImageLru.h"
#include "framecache/Store.h"
#include "workbench/Cache.h"
#include "workbench/MetaBuilder.h"
#include "workbench/Qoi.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImageReader>
#include <QLinearGradient>
#include <QPainter>
#include <QTemporaryDir>
#include <QVector>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

using namespace pvf;

namespace {

// Playback pacing of PlaybackController: 1000 / project fps, 30 fps here.
constexpr int kTickMs = 33;
constexpr int kFrames = 275;
const QSize kFrameSize(1280, 720);

struct Series
{
    QVector<double> ms;

    void add(double value) { ms.append(value); }

    double mean() const
    {
        if (ms.isEmpty())
            return 0.0;
        double sum = 0.0;
        for (double value : ms)
            sum += value;
        return sum / ms.size();
    }
    double percentile(double fraction) const
    {
        if (ms.isEmpty())
            return 0.0;
        QVector<double> sorted = ms;
        std::sort(sorted.begin(), sorted.end());
        const int index =
            std::clamp(int(fraction * sorted.size()), 0, int(sorted.size()) - 1);
        return sorted.at(index);
    }
    double max() const
    {
        return ms.isEmpty() ? 0.0 : *std::max_element(ms.begin(), ms.end());
    }
    void print(const char* label) const
    {
        std::printf("  %-34s n=%4d mean=%6.2f p50=%6.2f p90=%6.2f max=%6.2f\n",
                    label, int(ms.size()), mean(), percentile(0.50),
                    percentile(0.90), max());
    }
};

QImage makeFrame(int frame)
{
    QImage image(kFrameSize, QImage::Format_ARGB32_Premultiplied);
    image.fill(QColor(18, 22, 30));
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    QLinearGradient gradient(0, 0, kFrameSize.width(), kFrameSize.height());
    gradient.setColorAt(0.0, QColor(30 + frame % 60, 60, 160));
    gradient.setColorAt(1.0, QColor(180, 40 + frame % 80, 90));
    painter.fillRect(QRect(40 + frame % 200, 60, 380, 220), gradient);
    painter.setPen(Qt::white);
    QFont font(QStringLiteral("Sans Serif"));
    font.setPixelSize(72);
    painter.setFont(font);
    painter.drawText(QRect(60, 380, kFrameSize.width() - 120, 200),
                     Qt::AlignLeft | Qt::AlignTop,
                     QStringLiteral("frame %1 / hello world").arg(frame));
    painter.setPen(QPen(QColor(240, 220, 120), 6.0));
    painter.drawEllipse(QPointF(kFrameSize.width() / 2, kFrameSize.height() / 2),
                        120.0 + frame % 90, 120.0 + frame % 90);
    painter.end();
    return image;
}

workbench::FrameMeta makeMeta(int frame, bool raster)
{
    workbench::FrameMeta meta;
    meta.bytes = QByteArray("meta-") + QByteArray::number(frame)
                 + QByteArray(120, char('a' + frame % 26));
    meta.sha1 = QCryptographicHash::hash(meta.bytes, QCryptographicHash::Sha1);
    meta.hasRaster = raster;
    return meta;
}

workbench::Options benchOptions(qint64 memoryBudget)
{
    workbench::Options options;
    options.targetSize = kFrameSize;
    options.memoryBudgetBytes = memoryBudget;
    options.diskBudgetBytes = 1LL << 40;
    return options;
}

struct Fixture
{
    QTemporaryDir root;
    QVector<workbench::FrameMeta> metas;
    QString directory;

    QString cacheRoot() const
    {
        return QDir(root.path()).filePath(QStringLiteral("cache"));
    }
};

bool prepareCache(Fixture& fixture, int frames, bool raster)
{
    workbench::Cache cache(fixture.cacheRoot(), QString(),
                           benchOptions(256LL * 1024 * 1024));
    if (!cache.isValid())
    {
        std::printf("cache invalid: %s\n", qPrintable(cache.error()));
        return false;
    }
    fixture.directory = cache.directory();

    Series storeSeries;
    for (int frame = 0; frame < frames; ++frame)
    {
        workbench::FrameMeta meta = makeMeta(frame, raster);
        fixture.metas.append(meta);
        const QImage image = makeFrame(frame);
        QElapsedTimer timer;
        timer.start();
        const bool stored = cache.store(frame, meta, image);
        storeSeries.add(timer.nsecsElapsed() / 1e6);
        if (!stored)
            std::printf("store failed at frame %d\n", frame);
    }
    std::printf("[store] %d frames %dx%d %s\n", frames, kFrameSize.width(),
                kFrameSize.height(), raster ? "WebP" : "QOI");
    storeSeries.print("store()");
    return true;
}

// One playback pass: every frame looked up in order, as the viewport does.
void runPlayback(const Fixture& fixture, qint64 memoryBudget, int passes,
                 const char* label)
{
    workbench::Cache cache(fixture.cacheRoot(), QString(),
                           benchOptions(memoryBudget));
    if (!cache.isValid())
    {
        std::printf("cache invalid: %s\n", qPrintable(cache.error()));
        return;
    }

    std::printf("[lookup] %s (memory budget %lld MiB)\n", label,
                static_cast<long long>(memoryBudget / (1024 * 1024)));
    for (int pass = 1; pass <= passes; ++pass)
    {
        Series series;
        for (int i = 0; i < fixture.metas.size(); ++i)
        {
            bool hit = false;
            QElapsedTimer timer;
            timer.start();
            const QImage image = cache.lookup(i, fixture.metas.at(i), &hit);
            series.add(timer.nsecsElapsed() / 1e6);
            if (image.isNull() || !hit)
                std::printf("  unexpected miss at %d\n", i);
        }
        char name[64];
        std::snprintf(name, sizeof(name), "pass %d lookup()", pass);
        series.print(name);
    }
    std::printf("  memoryFrames after passes=%d (frames=%d)\n",
                cache.stats().memoryFrames, int(fixture.metas.size()));
}

void benchMicro(const Fixture& fixture)
{
    framecache::Options storeOptions;
    storeOptions.directory = fixture.directory;
    storeOptions.budgetBytes = 1LL << 40;
    storeOptions.extensions = {QStringLiteral("webp"), QStringLiteral("qoi")};
    framecache::Store store(std::move(storeOptions));
    if (!store.isValid())
        return;

    Series recordSeries;
    Series readSeries;
    Series decodeSeries;
    Series convertSeries;

    for (int i = 0; i < fixture.metas.size(); ++i)
    {
        QElapsedTimer recordTimer;
        recordTimer.start();
        const auto record =
            store.record(workbench::frameContentKey(fixture.metas.at(i)));
        recordSeries.add(recordTimer.nsecsElapsed() / 1e6);
        if (!record)
            continue;

        const QString path = store.pathFor(*record);
        const bool qoi = record->codec == QStringLiteral("qoi");

        QByteArray bytes;
        QImage image;
        QElapsedTimer readTimer;
        readTimer.start();
        if (qoi)
        {
            QFile file(path);
            if (file.open(QIODevice::ReadOnly))
                bytes = file.readAll();
        }
        else
        {
            QImageReader reader(path, QByteArrayLiteral("webp"));
            reader.setAutoTransform(false);
            image = reader.read();
        }
        readSeries.add(readTimer.nsecsElapsed() / 1e6);

        if (qoi)
        {
            QElapsedTimer decodeTimer;
            decodeTimer.start();
            image = workbench::decodeQoi(bytes);
            decodeSeries.add(decodeTimer.nsecsElapsed() / 1e6);
        }
        if (image.isNull())
            continue;

        QElapsedTimer convertTimer;
        convertTimer.start();
        const QImage converted =
            image.format() == QImage::Format_ARGB32_Premultiplied
                ? image
                : image.convertToFormat(
                      QImage::Format_ARGB32_Premultiplied);
        convertSeries.add(convertTimer.nsecsElapsed() / 1e6);
        Q_UNUSED(converted);
    }

    std::printf("[micro] %d stored frames\n", int(fixture.metas.size()));
    recordSeries.print("Store::record(key)");
    readSeries.print("file read (+ webp decode)");
    decodeSeries.print("QOI decode only");
    convertSeries.print("convertToFormat(ARGB32_PM)");
}

// Decode-ahead simulation.  Both runs walk the sequence on the same 33 ms
// pacing loop the app uses (PlaybackController's 1000/fps timer); the first
// decodes inside the tick like lookup() does today, the second keeps a worker
// decoding the next frames into an ImageLru so the tick only reads it.  The
// interesting pair is UI-thread time per tick versus achieved frame spacing:
// the worker removes the decode from the tick but the pacing interval still
// sets the frame rate.
void benchPrefetch(const Fixture& fixture)
{
    constexpr int kLookahead = 4;

    framecache::Options storeOptions;
    storeOptions.directory = fixture.directory;
    storeOptions.budgetBytes = 1LL << 40;
    storeOptions.extensions = {QStringLiteral("webp"), QStringLiteral("qoi")};
    framecache::Store store(std::move(storeOptions));
    if (!store.isValid())
        return;

    struct Job
    {
        QString key;
        QString path;
        QString codec;
    };
    QVector<Job> jobs;
    for (const workbench::FrameMeta& meta : fixture.metas)
    {
        const auto record = store.record(workbench::frameContentKey(meta));
        if (!record)
            continue;
        jobs.append(Job{workbench::frameContentKey(meta),
                        store.pathFor(*record), record->codec});
    }
    if (jobs.size() != fixture.metas.size())
        return;

    auto pacedLoop = [&jobs](Series& series, double& spanMs, auto&& tick) {
        const auto start = std::chrono::steady_clock::now();
        auto next = start;
        for (int i = 0; i < jobs.size(); ++i)
        {
            QElapsedTimer timer;
            timer.start();
            tick(i);
            series.add(timer.nsecsElapsed() / 1e6);
            next += std::chrono::milliseconds(kTickMs);
            std::this_thread::sleep_until(next);
        }
        spanMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - start)
                     .count();
    };

    workbench::Cache cache(fixture.cacheRoot(), QString(),
                           benchOptions(256LL * 1024 * 1024));
    if (!cache.isValid())
        return;

    Series baselineUi;
    double baselineSpanMs = 0.0;
    pacedLoop(baselineUi, baselineSpanMs, [&](int index) {
        bool hit = false;
        cache.lookup(index, fixture.metas.at(index), &hit);
    });

    struct Pipeline
    {
        framecache::ImageLru lru{256LL * 1024 * 1024};
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Job> queue;
        bool stop = false;
    } pipeline;

    std::thread worker([&pipeline]() {
        for (;;)
        {
            Job job;
            {
                std::unique_lock<std::mutex> lock(pipeline.mutex);
                pipeline.wake.wait(lock, [&pipeline]() {
                    return pipeline.stop || !pipeline.queue.empty();
                });
                if (pipeline.stop && pipeline.queue.empty())
                    return;
                job = pipeline.queue.front();
                pipeline.queue.pop_front();
            }

            QImage image;
            if (job.codec == QStringLiteral("qoi"))
            {
                QFile file(job.path);
                if (file.open(QIODevice::ReadOnly))
                    image = workbench::decodeQoi(file.readAll());
            }
            else
            {
                QImageReader reader(job.path, QByteArrayLiteral("webp"));
                reader.setAutoTransform(false);
                image = reader.read();
            }
            if (!image.isNull()
                && image.format() != QImage::Format_ARGB32_Premultiplied)
                image = image.convertToFormat(
                    QImage::Format_ARGB32_Premultiplied);

            if (!image.isNull())
            {
                std::lock_guard<std::mutex> lock(pipeline.mutex);
                pipeline.lru.put(job.key, image);
            }
        }
    });

    // Each frame is queued once: the first lookahead window up front, then one
    // more frame per tick.  That is the dedupe an async lookup would need.
    auto askfor = [&](int index) {
        if (index < 0 || index >= jobs.size())
            return;
        std::lock_guard<std::mutex> lock(pipeline.mutex);
        pipeline.queue.push_back(jobs.at(index));
        pipeline.wake.notify_one();
    };
    for (int ahead = 0; ahead <= kLookahead; ++ahead)
        askfor(ahead);

    Series pipelinedUi;
    double pipelinedSpanMs = 0.0;
    int uiFallbackDecodes = 0;
    pacedLoop(pipelinedUi, pipelinedSpanMs, [&](int index) {
        askfor(index + kLookahead + 1);

        std::optional<QImage> image;
        {
            std::lock_guard<std::mutex> lock(pipeline.mutex);
            image = pipeline.lru.get(jobs.at(index).key);
        }
        if (image)
            return;

        // Not decoded yet: today's synchronous path, on the UI thread.
        ++uiFallbackDecodes;
        bool hit = false;
        cache.lookup(index, fixture.metas.at(index), &hit);
    });

    {
        std::lock_guard<std::mutex> lock(pipeline.mutex);
        pipeline.stop = true;
        pipeline.wake.notify_one();
    }
    worker.join();

    std::printf("[prefetch] %d ticks paced at %d ms (%d frames lookahead)\n",
                int(jobs.size()), kTickMs, kLookahead);
    baselineUi.print("decode inside the tick (today)");
    pipelinedUi.print("decode ahead of the tick (worker)");
    std::printf("  ticks served by the worker=%d, UI fallback decodes=%d\n",
                int(jobs.size()) - uiFallbackDecodes, uiFallbackDecodes);
    std::printf("  spacing: baseline %.2f ms (%.1f fps), pipelined %.2f ms "
                "(%.1f fps), pacing floor %.1f fps\n",
                baselineSpanMs / jobs.size(),
                jobs.size() * 1000.0 / baselineSpanMs,
                pipelinedSpanMs / jobs.size(),
                jobs.size() * 1000.0 / pipelinedSpanMs, 1000.0 / kTickMs);
}

void benchMetaBuild()
{
    model::Project project;
    project.settings.width = 1920;
    project.settings.height = 1080;

    model::Entity entity;
    entity.uuid = QStringLiteral("uuid-title");
    entity.name = QStringLiteral("title");
    entity.start = 0;
    entity.end = kFrames;
    entity.content.kind = ContentKind::Text;
    entity.content.text.text = QStringLiteral("hello world");
    entity.content.text.pixelSize = 96;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        model::Keyframe key;
        key.frame = frame;
        key.x = frame * 3.0;
        key.y = 40.0;
        key.scaleX = 1.0;
        key.scaleY = 1.0;
        key.opacity = 1.0;
        key.visible = true;
        model::upsertKeyframe(entity.keyframes, key);
    }
    project.entities.insert(entity.uuid, entity);

    QTemporaryDir root;
    assets::AssetStore assetStore(root.path());
    workbench::Options options;
    options.scalePercent = 50;
    options.maxWidth = 1280;
    options.expandPercent = 0;
    options.targetSize = workbench::cacheSizeFor(project, 50, 1280, 0);
    const workbench::MetaBuilder builder(project, assetStore);

    Series series;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        QElapsedTimer timer;
        timer.start();
        const workbench::FrameMeta meta = builder.build(frame, QString(), options);
        series.add(timer.nsecsElapsed() / 1e6);
        if (meta.sha1.isEmpty())
            std::printf("  empty meta at %d\n", frame);
    }
    // A decode-ahead worker still needs the meta of every frame it prefetches
    // (the content key comes from it), so this is part of the async price.
    std::printf("[meta] target %dx%d, %d frames\n", options.targetSize.width(),
                options.targetSize.height(), kFrames);
    series.print("MetaBuilder::build");
}

} // namespace

int main(int argc, char** argv)
{
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);

    std::printf("=== QOI (vector frames) ===\n");
    Fixture qoi;
    if (prepareCache(qoi, kFrames, false))
    {
        runPlayback(qoi, 256LL * 1024 * 1024, 2,
                    "default 256 MiB budget (holds 72 frames)");
        runPlayback(qoi, 4LL * 1024 * 1024 * 1024, 2,
                    "4 GiB budget (holds the whole sequence)");
        benchMicro(qoi);
        benchPrefetch(qoi);
    }

    std::printf("=== WebP (raster frames) ===\n");
    Fixture webp;
    if (prepareCache(webp, 24, true))
    {
        runPlayback(webp, 256LL * 1024 * 1024, 2, "default 256 MiB budget");
        benchMicro(webp);
        benchPrefetch(webp);
    }

    std::printf("=== meta ===\n");
    benchMetaBuild();

    return 0;
}
