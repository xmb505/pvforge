#pragma once

#include "html2/PvhtmlRenderer.h"
#include "htmlcache/FrameKey.h"

#include <QFuture>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QMutexLocker>
#include <QObject>
#include <QRecursiveMutex>
#include <QSharedPointer>
#include <QString>
#include <QThread>
#include <QVector>

#include <atomic>
#include <memory>

namespace pvf::htmlcache {
class MemoryCache;
class TieredCache;
}

namespace pvf::html2 {

class FrameCacheWorker;
class FrameDiskWorker;
class FrontendWorker;
class DiskCacheProxy;
class LockedFrameCache;
class FinalRendererWorker;

struct Stats
{
    int memoryHits = 0;
    int diskHits = 0;
    int renders = 0;
    int prefetched = 0;
};

// Manages the three headless browsers described in docs/AI/ENTITY_MODEL.md 6.5:
//
//  - frontend: renders the current low-resolution frame on a private QThread,
//    one at a time, and is started by start();
//  - cache:    renders prefetched low-resolution frames on a second private
//    QThread, one at a time, and is started by start();
//  - final:    renders high-resolution frames for export. It is started lazily
//    by the first finalFrame() and lives on a private service-owned thread;
//    final frames are never cached.
//
// Threading of the final renderer: the renderer, its browser and every QObject
// they create belong to one dedicated thread owned by the service, so they are
// created and destroyed on that same thread and never touched from a foreign
// one. finalFrame() and stopFinal() may therefore be called from any thread;
// each call is handed to the final thread and blocks until it finishes (calls
// from different threads are serialised). This is what lets stop() reclaim the
// final browser even when an export worker created it: stop() asks the final
// thread to shut down and joins it instead of leaking the renderer.
//
// Low-resolution frames go through TieredCache(MemoryCache,
// DiskCache(cacheRoot)), with 256 MB / 2 GB defaults that the constructor
// overrides. The key is assetHash + local frame + variables +
// output size + frontend Chrome version + entry file hash. With
// timeDependent=false the request is normalised to localFrame=0, time=0 before
// both the lookup and the render, so every timeline frame shares one entry.
//
// requestLowRes(), lowResWait(), frame(), finalFrame(), prefetch() and the
// cancellation helpers are meant to be called from the thread that owns the
// service (usually the UI thread). The memory tier is guarded by a mutex; the
// SQLite-backed DiskCache lives on its own thread because QSqlDatabase
// connections are bound to their creating thread. Prefetch failures are
// warnings; they never terminate the service.
class HtmlFrameService : public QObject
{
    Q_OBJECT
    friend class FrameCacheWorker;
    friend class FrontendWorker;

public:
    explicit HtmlFrameService(QString cacheRoot,
                              qint64 memoryBytes = 256LL * 1024 * 1024,
                              qint64 diskBytes = 2LL * 1024 * 1024 * 1024,
                              QObject* parent = nullptr);
    ~HtmlFrameService() override;

    HtmlFrameService(const HtmlFrameService&) = delete;
    HtmlFrameService& operator=(const HtmlFrameService&) = delete;

    // Explicit Chromium-based browser path for all three renderers. Empty
    // means auto-detection. Starting with a path that cannot be executed makes
    // start() (or the first finalFrame()) fail. Calling this while running is
    // recorded but needs stop()/start() to take effect.
    void setChromeExecutable(const QString& path);
    QString chromeExecutable() const { return m_chromeExecutable; }

    // Starts the frontend and cache browsers. Returns false when either fails;
    // in that case nothing is left running. The final browser is not started.
    bool start(QString* error = nullptr);
    void stop();
    bool isRunning() const;

    // Export-only instances skip the preview/prefetch browsers: finalFrame()
    // starts just the final renderer, and no low-resolution cache is created.
    // Must be set before the first frame request.
    void setFinalOnly(bool finalOnly)
    {
        QMutexLocker locker(&m_lifecycleMutex);
        m_finalOnly = finalOnly;
    }

    // Low resolution, synchronous compatibility entry point. Internally it is
    // requestLowRes() plus an unbounded wait, so the caller blocks but the
    // frontend renderer still runs on its own thread.
    QImage frame(const FrameRequest& request, QString* error = nullptr);
    // High resolution: always uses the final browser. Nothing is cached. The
    // final browser is created lazily on the service's private final thread; a
    // call from any thread blocks until that thread finished the frame. An
    // out-of-range size is rejected before any browser is started.
    QImage finalFrame(const FrameRequest& request, QString* error = nullptr);

    // Releases the final renderer, its browser and the private final thread, so
    // the next finalFrame() starts from a fresh renderer. Can be called from
    // any thread and is safe when no final renderer exists.
    void stopFinal();
    // True while the final renderer exists and its browser is running.
    bool finalRunning() const;

    // Low resolution, asynchronous. A cache hit returns an already finished
    // future; a miss is queued for the frontend worker. Queuing a newer miss
    // cancels the previously queued (not yet running) miss.
    QFuture<QImage> requestLowRes(const FrameRequest& request);

    // Cache-only lookup; never renders, waits, or runs an event loop. Safe to
    // call from paintEvent(). Returns a null image on a miss.
    QImage cachedLowRes(const FrameRequest& request);

    // requestLowRes() plus at most maxWaitMs of waiting (negative waits
    // forever). A timeout returns a null image with error="timeout" while the
    // background request keeps running; it is not cancelled.
    QImage lowResWait(const FrameRequest& request, int maxWaitMs, QString* error = nullptr);

    // Cancels the queued frontend request. The frame currently rendering is
    // allowed to finish; a cancelled request emits no frameReady/frameFailed.
    void cancelPendingLowRes();

    // Replaces the pending prefetch batch with `requests` (older pending work
    // is discarded, the frame currently rendering is allowed to finish) and
    // wakes the cache thread. Requests already in the cache are not rendered
    // again but still emit prefetchedFrame so the batch stays observable.
    void prefetch(const QVector<FrameRequest>& requests);
    void clearAsset(const AssetHash& assetHash);

    QString chromeVersion() const;
    Stats stats() const;

signals:
    void prefetchedFrame(const AssetHash& assetHash, int localFrame);
    void prefetchError(const QString& message);
    // Emitted when a low-resolution request produced an image (fresh render or
    // a cache fill that happened after the caller's initial miss).
    void frameReady(const AssetHash& assetHash, int localFrame, const QImage& image);
    void frameFailed(const AssetHash& assetHash, int localFrame, const QString& error);

private:
    enum class CacheTier
    {
        Miss,
        Memory,
        Disk
    };

    struct LowResOutcome;
    struct LowResSubmission;

    // One heap block owns the state a detached frontend thread still needs
    // after the service is gone. The thread keeps a shared_ptr to this block
    // and never touches `alive`/`owner` without holding `mutex`, so the service
    // clears `alive` (and then `owner`) under the lock before it starts
    // destroying members. Shared ownership means the block outlives the
    // service: a frame still rendering at stop() simply finds alive == false
    // and drops its submission instead of calling into freed memory.
    struct SharedState
    {
        SharedState(HtmlFrameService* service, QThread* frontend)
            : owner(service)
            , frontendThread(frontend)
        {
        }

        QMutex mutex;
        // Cleared by stop()/the destructor while `mutex` is held. The worker
        // checks it before every service callback.
        std::atomic_bool alive{true};
        // Non-atomic on purpose: only ever read or written under `mutex`.
        HtmlFrameService* owner = nullptr;
        QThread* frontendThread = nullptr;
        template <typename Fn>
        void exec(const Fn& fn);
    };

    // Memoised entry-file hash: the key is the absolute path of the entry
    // file, the value its size, its modification time and its SHA-256.
    struct EntryHashMemo
    {
        qint64 size = 0;
        qint64 modifiedMs = 0;
        QString sha256;
    };

    bool ensureStarted(QString* error);
    FrameRequest normalizedRequest(const FrameRequest& request) const;
    htmlcache::FrameKey keyFor(const FrameRequest& request) const;
    QString entryHashFor(const QString& bundleDir, const QString& entry) const;

    QFuture<QImage> submitLowRes(const FrameRequest& request,
                                 QSharedPointer<LowResOutcome>* outcome);
    void finishLowRes(const LowResSubmission& submission, const QImage& image,
                      const QString& error, bool notify);
    void queueFrameReady(const AssetHash& assetHash, int localFrame, const QImage& image);
    void queueFrameFailed(const AssetHash& assetHash, int localFrame, const QString& error);

    CacheTier lookupCached(const htmlcache::FrameKey& key, QImage* image);
    void storeCached(const htmlcache::FrameKey& key, const QImage& image);

    void noteHit(CacheTier tier);
    void noteRender();
    void notePrefetched();
    void queuePrefetchedSignal(const AssetHash& assetHash, int localFrame);
    void queuePrefetchError(const QString& message);

    QString m_cacheRoot;
    qint64 m_memoryBytes = 0;
    qint64 m_diskBytes = 0;
    QString m_chromeExecutable;
    QString m_chromeVersion;
    bool m_running = false;
    bool m_finalOnly = false;
    // Guards start()/stop()/isRunning() and the worker pointers.  Recursive
    // because ensureStarted() checks isRunning() and then calls start().
    // Export sessions may call finalFrame()/stopFinal() from their own thread
    // while the UI stops the preview service (issue #126).
    mutable QRecursiveMutex m_lifecycleMutex;

    // Worker threads, one owner each.  Declaration order is destruction
    // order (reverse): the cache/disk proxies below are declared after the
    // disk worker, so they die first and never touch a destroyed worker.  All
    // three hold a raw back-pointer to this service and are started by start()
    // and joined by stop(); the destructor calls stop() before any member dies,
    // so a worker can never signal a half-destroyed service.
    std::unique_ptr<FrontendWorker> m_frontendWorker;
    // Owner thread of the final (export) renderer. Declared here so stop() can
    // join it before the caches below are torn down. Shared ownership lets a
    // finalFrame() that is already running keep the worker (and its renderer)
    // alive if another thread stops the service at the same time.
    std::shared_ptr<FinalRendererWorker> m_finalWorker;
    mutable QMutex m_finalMutex; // guards m_finalWorker
    std::unique_ptr<FrameCacheWorker> m_cacheWorker;

    QMutex m_cacheMutex;
    // Memo for entryHashFor(), read from the UI thread, the frontend thread
    // and the prefetch thread. It has its own lock: m_cacheMutex guards the
    // memory tier and must stay independent, and the memo lock is never held
    // across file I/O.
    mutable QMutex m_entryHashMutex;
    mutable QHash<QString, EntryHashMemo> m_entryHashMemo;
    std::unique_ptr<htmlcache::MemoryCache> m_memory;
    std::unique_ptr<FrameDiskWorker> m_diskWorker;
    std::unique_ptr<LockedFrameCache> m_memoryProxy;
    std::unique_ptr<DiskCacheProxy> m_diskProxy;
    std::unique_ptr<htmlcache::TieredCache> m_tiered;

    // Shared with every FrontendWorker, and outlives both the worker and the
    // service. stop() clears its alive flag under its mutex before joining the
    // worker and before any other member is torn down, so a worker that can
    // still be running never reaches a dead service.
    std::shared_ptr<SharedState> m_shared;

    std::atomic<int> m_memoryHits{0};
    std::atomic<int> m_diskHits{0};
    std::atomic<int> m_renders{0};
    std::atomic<int> m_prefetched{0};
};

} // namespace pvf::html2
