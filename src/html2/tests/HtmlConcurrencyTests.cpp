// Lifecycle/concurrency tests for HtmlFrameService (issue #126).
//
// A dedicated executable: these cases never launch Chrome by default (they
// point the service at a missing executable), so they are fast and
// deterministic, and Html2Tests.cpp stays inside the code-size ratchet.

#include "html2/HtmlFrameService.h"
#include "html2/PvhtmlRenderer.h"

#include "html2framehelpers.h"

#include <QDir>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>
#include <thread>

using namespace pvf;
using namespace pvf::html2::test;

class HtmlConcurrencyTest : public QObject
{
    Q_OBJECT

private slots:
    void startStopFromTwoThreads()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());

        for (int iteration = 0; iteration < 10; ++iteration)
        {
            const QString cache =
                QDir(root.path()).filePath(QStringLiteral("html-%1").arg(iteration));
            html2::HtmlFrameService service(cache, 1 << 20, 1 << 20);
            service.setChromeExecutable(QStringLiteral("/nonexistent/chrome"));

            std::thread starter([&service] {
                QString error;
                service.start(&error);
            });
            std::thread stopper([&service] { service.stop(); });
            starter.join();
            stopper.join();

            QVERIFY(!service.isRunning());
        }
    }

    void finalOnlyNeverStartsPreviewBrowsers()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        html2::HtmlFrameService service(
            QDir(root.path()).filePath(QStringLiteral("export")), 1 << 20,
            1 << 20);
        service.setChromeExecutable(QStringLiteral("/nonexistent/chrome"));
        service.setFinalOnly(true);

        html2::FrameRequest request;
        request.bundleDir = root.path();
        request.size = QSize(64, 64);
        request.timeoutMs = 500;

        QString error;
        const QImage image = service.finalFrame(request, &error);
        QVERIFY(image.isNull());
        QVERIFY(!error.isEmpty());
        // Only the final renderer may exist; the frontend/cache service stays
        // down, so isRunning() (which reflects the preview browsers) is false.
        QVERIFY(!service.isRunning());
        service.stopFinal();
    }

    // P0 regression (issue #126 review): requestLowRes() immediately followed
    // by stop() and destruction of the service. The frontend thread used to
    // call m_service->finishLowRes() for the frame it was rendering, i.e. it
    // dereferenced the destroyed service. Two variants:
    //  - default: the service points at a missing executable, so the worker
    //    wakes up and tries to fail the request on its own thread right next to
    //    the teardown. No browser, deterministic.
    //  - optional: PVF_HTML2_UAF_CHROME=1 keeps a real render in flight (a
    //    delayed bundle), which needs Chrome; it is skipped when none exists.
    void requestLowResThenDestroy_data()
    {
        QTest::addColumn<bool>("withBrowser");
        QTest::newRow("broken-browser") << false;
        QTest::newRow("opt-in-real-chrome") << true;
    }

    void requestLowResThenDestroy()
    {
        QFETCH(bool, withBrowser);
        if (withBrowser && qEnvironmentVariable("PVF_HTML2_UAF_CHROME") != QStringLiteral("1"))
            QSKIP("set PVF_HTML2_UAF_CHROME=1 to keep a real Chrome render in flight");
        if (withBrowser)
            requireChrome();

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString bundle = withBrowser ? buildDelayedBundle(root.path(), 300)
                                           : buildSimpleBundle(root.path());
        QVERIFY(!bundle.isEmpty());

        const int renderersBefore = pvf::html2::PvhtmlRenderer::liveInstanceCount();

        for (int iteration = 0; iteration < (withBrowser ? 3 : 20); ++iteration)
        {
            auto service = std::make_unique<pvf::html2::HtmlFrameService>(
                QDir(root.path()).filePath(QStringLiteral("cache-%1").arg(iteration)), 1 << 20,
                1 << 20);
            if (!withBrowser)
                service->setChromeExecutable(QStringLiteral("/nonexistent/chrome"));

            pvf::html2::FrameRequest request =
                lowResRequest(bundle, QStringLiteral("uaf-%1").arg(iteration));
            request.timeoutMs = 2000;

            QFuture<QImage> future = service->requestLowRes(request);
            service->stop();
            service.reset();
            // The worker may still be failing the request after the service is
            // gone; a use-after-free crashes here. Failures of a cancelled
            // request leave the future empty either way.
            waitBriefly(20);
            QCOMPARE(future.resultCount(), 0);
        }

        // However the worker ends, it must terminate and release its renderer.
        QVERIFY(waitFor(
            [&renderersBefore] {
                return pvf::html2::PvhtmlRenderer::liveInstanceCount() == renderersBefore;
            },
            15000));
    }

    // stop() must also fail the request that is queued but not yet rendering
    // while the service is still alive; otherwise the caller's QFuture hangs
    // forever on a "cancelled" request.
    void stopFailsQueuedRequest()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString bundle = buildSimpleBundle(root.path());
        QVERIFY(!bundle.isEmpty());

        pvf::html2::HtmlFrameService service(
            QDir(root.path()).filePath(QStringLiteral("cache")), 1 << 20, 1 << 20);
        service.setChromeExecutable(QStringLiteral("/nonexistent/chrome"));

        QFuture<QImage> first = service.requestLowRes(lowResRequest(bundle, QStringLiteral("a")));
        // A second, different request replaces the first one in the queue.
        QFuture<QImage> second = service.requestLowRes(lowResRequest(bundle, QStringLiteral("b"), 1));
        service.stop();
        QVERIFY(first.isFinished());
        QVERIFY(second.isFinished());
        QCOMPARE(first.resultCount(), 0);
    }
};

QTEST_MAIN(HtmlConcurrencyTest)
#include "HtmlConcurrencyTests.moc"
