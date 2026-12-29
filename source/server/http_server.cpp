#include <string>
#include <map>
#include <mutex>
#include <vector>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <json-c/json.h>
#include <pthread.h>
#include <unistd.h>
#include "http/httplib.h"
#include "server/http_server.h"
#include "server/icon0_png.h"
#include "clients/remote_client.h"
#include "clients/archiveorg.h"
#include "clients/baseclient.h"
#include "clients/ftpclient.h"
#include "clients/nfsclient.h"
#include "clients/smbclient.h"
#include "clients/sftpclient.h"
#include "clients/webdav.h"
#include "config.h"
#include "fs.h"
#include "json_object_ref.h"
#include "util.h"

#define SUCCESS_MSG "{ \"result\": { \"success\": true, \"error\": null } }"
#define FAILURE_MSG "{ \"result\": { \"success\": false, \"error\": \"%s\" } }"
#define SUCCESS_MSG_LEN 48
#define PKG_INITIAL_REQUEST_SIZE 8388608ul
// Maximum worker count the parallel background downloader accepts.
#define MAX_PARALLEL_DOWNLOAD_THREADS 6
// Read buffer handed to pooled clients through SetReadBufferSize for
// background downloads: several workers run at once, so each keeps its
// per-connection read buffer small.
#define DOWNLOAD_READ_BUFFER_SIZE (1024 * 1024)
#define MIN(a,b) (((a)<(b))?(a):(b))

using namespace httplib;

Server *svr;
int http_server_port = 6701;
int ezremote_client_port = 9090;
static pthread_t bg_download_thread;
static uint64_t g_dl_offset;
static bool stop_download = false;
static bool stop_server = false;
static bool in_rest_mode = false;
static pthread_mutex_t download_pause_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t download_pause_cond = PTHREAD_COND_INITIALIZER;

namespace HttpServer
{
    static int DownloadFtpCallback(int64_t xfered, void *arg)
    {
        *g_bytes_transfered = g_dl_offset + xfered;
        return 1;
    }

    std::string dump_headers(const Headers &headers)
    {
        std::string s;
        char buf[BUFSIZ];

        for (auto it = headers.begin(); it != headers.end(); ++it)
        {
            const auto &x = *it;
            snprintf(buf, sizeof(buf), "%s: %s\n", x.first.c_str(), x.second.c_str());
            s += buf;
        }

        return s;
    }

    std::string log(const Request &req, const Response &res)
    {
        std::string s;
        char buf[BUFSIZ];

        s += "================================\n";

        snprintf(buf, sizeof(buf), "%s %s %s", req.method.c_str(),
                 req.version.c_str(), req.path.c_str());
        s += buf;

        std::string query;
        for (auto it = req.params.begin(); it != req.params.end(); ++it)
        {
            const auto &x = *it;
            snprintf(buf, sizeof(buf), "%c%s=%s",
                     (it == req.params.begin()) ? '?' : '&', x.first.c_str(),
                     x.second.c_str());
            query += buf;
        }
        snprintf(buf, sizeof(buf), "%s\n", query.c_str());
        s += buf;

        s += dump_headers(req.headers);

        s += "--------------------------------\n";

        snprintf(buf, sizeof(buf), "%d %s\n", res.status, res.version.c_str());
        s += buf;
        s += dump_headers(res.headers);
        s += "\n";

        if (!res.body.empty())
        {
            s += res.body;
        }

        s += "\n";

        return s;
    }

    void failed(Response &res, int status, const std::string &msg)
    {
        res.status = status;
        char response_msg[msg.length() + strlen(FAILURE_MSG) + 2];
        snprintf(response_msg, sizeof(response_msg), "{ \"result\": { \"success\": false, \"error\": \"%s\" } }", msg.c_str());
        res.set_content(response_msg, strlen(response_msg), "application/json");
        return;
    }

    void bad_request(Response &res, const std::string &msg)
    {
        failed(res, 200, msg);
        return;
    }

    void success(Response &res)
    {
        res.status = 200;
        res.set_content(SUCCESS_MSG, SUCCESS_MSG_LEN, "application/json");
        return;
    }

    static const size_t CLIENT_POOL_MAX_IDLE = 12;

    static std::mutex client_pool_mutex;
    static std::map<std::string, std::vector<RemoteClient *>> client_pool_idle;
    static std::map<RemoteClient *, std::string> client_pool_key;
    static std::map<RemoteClient *, time_t> client_pool_idle_since;

    static std::string ClientPoolKey(const HostInfo &host_info)
    {
        return std::to_string(host_info.type) + "|" + host_info.url + "|" +
               host_info.username + "|" + host_info.password + "|" + host_info.referer;
    }

    static RemoteClient *CreatePooledClient(const HostInfo &host_info)
    {
        RemoteClient *client = nullptr;

        if (host_info.type == CLIENT_TYPE_SMB)
        {
            client = new SmbClient();
        }
        else if (host_info.type == CLIENT_TYPE_SFTP)
        {
            client = new SFTPClient();
        }
        else if (host_info.type == CLIENT_TYPE_NFS)
        {
            client = new NfsClient();
        }
        else if (host_info.type == CLIENT_TYPE_FTP)
        {
            client = new FtpClient();
        }
        else if (host_info.type == CLIENT_TYPE_WEBDAV)
        {
            client = new WebDAVClient();
        }
        else if (host_info.type == CLIENT_TYPE_HTTP_SERVER)
        {
            if (host_info.http_server_type.compare(HTTP_SERVER_ARCHIVEORG) == 0)
            {
                client = new ArchiveOrgClient();
            }
            else
            {
                client = new BaseClient();
            }
        }
        else if (host_info.type == CLIENT_TYPE_FILEHOST)
        {
            client = new BaseClient();
        }

        if (client == nullptr)
        {
            return nullptr;
        }

        // File-host payloads carry the referer their source page requires;
        // set it before Connect so the origin default does not win.
        if (!host_info.referer.empty() &&
            (host_info.type == CLIENT_TYPE_HTTP_SERVER || host_info.type == CLIENT_TYPE_FILEHOST))
        {
            ((BaseClient *)client)->SetReferer(host_info.referer);
        }

        client->Connect(host_info.url, host_info.username, host_info.password);

        if (host_info.type == CLIENT_TYPE_HTTP_SERVER &&
            host_info.http_server_type.compare(HTTP_SERVER_GITHUB) == 0)
        {
            BaseClient *base_client = (BaseClient *)client;
            base_client->SetClientPathEncoding(false);
        }

        return client;
    }

    static bool ClientIsConnected(RemoteClient *client)
    {
        return client != nullptr && client->IsConnected();
    }

    static void DestroyPooledClient(RemoteClient *client)
    {
        client->Quit();
        delete client;
    }

    // "reusable" says whether the returned client may be kept in the pool and
    // handed out to another request after it is released. When it is false a
    // fresh connection is created and it is destroyed on release.
    static RemoteClient *AcquireRemoteClient(const HostInfo &host_info, bool reusable)
    {
        const std::string key = ClientPoolKey(host_info);
        std::vector<RemoteClient *> expired;
        RemoteClient *client = nullptr;

        if (reusable)
        {
            std::lock_guard<std::mutex> lock(client_pool_mutex);

            auto idle = client_pool_idle.find(key);
            while (idle != client_pool_idle.end() && !idle->second.empty())
            {
                RemoteClient *candidate = idle->second.back();
                idle->second.pop_back();

                auto idle_since = client_pool_idle_since.find(candidate);
                bool too_old = idle_since != client_pool_idle_since.end() &&
                               (time(NULL) - idle_since->second) > (time_t)candidate->GetMaxIdleTimeout();
                client_pool_idle_since.erase(candidate);

                if (too_old)
                {
                    // The server may have dropped the session while it was
                    // idle. Drop it and try the next one.
                    client_pool_key.erase(candidate);
                    expired.push_back(candidate);
                    continue;
                }

                client = candidate;
                break;
            }
        }

        for (RemoteClient *expired_client : expired)
        {
            DestroyPooledClient(expired_client);
        }

        if (client == nullptr)
        {
            // Connecting can block, so never do it while holding the pool mutex.
            client = CreatePooledClient(host_info);
            if (client == nullptr)
            {
                return nullptr;
            }

            if (reusable)
            {
                std::lock_guard<std::mutex> lock(client_pool_mutex);
                client_pool_key[client] = key;
            }
        }

        return client;
    }

    static void ReleasePooledClient(RemoteClient *client, bool success)
    {
        bool pooled = false;

        {
            std::lock_guard<std::mutex> lock(client_pool_mutex);

            auto key = client_pool_key.find(client);
            if (key != client_pool_key.end() && success && ClientIsConnected(client))
            {
                std::vector<RemoteClient *> &idle = client_pool_idle[key->second];
                if (idle.size() < CLIENT_POOL_MAX_IDLE)
                {
                    client->ResetTransferState();
                    idle.push_back(client);
                    client_pool_idle_since[client] = time(NULL);
                    pooled = true;
                }
            }

            if (!pooled)
            {
                client_pool_key.erase(client);
            }
        }

        if (!pooled)
        {
            DestroyPooledClient(client);
        }
    }

    void ClearClientPool()
    {
        std::vector<RemoteClient *> clients;

        {
            std::lock_guard<std::mutex> lock(client_pool_mutex);

            for (auto &entry : client_pool_idle)
            {
                for (RemoteClient *client : entry.second)
                {
                    clients.push_back(client);
                }
            }

            // Clients still checked out are not destroyed here. Their key is
            // dropped, so they get destroyed when they are released.
            client_pool_idle.clear();
            client_pool_key.clear();
            client_pool_idle_since.clear();
        }

        for (RemoteClient *client : clients)
        {
            DestroyPooledClient(client);
        }
    }

    // Returns a client to the pool. "success" says whether the last operation
    // on it succeeded; a client that failed is never handed out again. Clients
    // that were not acquired as reusable are not in the pool and get destroyed.
    static void ReleaseRemoteClient(RemoteClient *tmp_client, bool success)
    {
        if (tmp_client == nullptr)
        {
            return;
        }

        ReleasePooledClient(tmp_client, success);
    }

    // -----------------------------------------------------------------------
    // Parallel partitioned background downloads, ported from the client's
    // actions.cpp pipeline.
    //
    // The file is split into N = EZ_SERVER_PARALLEL_DOWNLOAD_THREADS static
    // partitions of ceil(total/N) bytes. One worker thread per partition
    // streams its range through its own pooled connection; a staging buffer
    // publishes each finished piece to a capped FIFO queue; one writer
    // thread lands the pieces at their absolute offsets and keeps the resume
    // sidecar up to date.
    //
    // A monotonic coordinator owns the part file's allocated size: worker i
    // grows the file up to its start offset (zero-filled) before opening its
    // request, the writer bumps the same counter under the same lock after
    // each piece, and the file is never shrunk - so no connection can idle
    // during zero-fill and no extension can cut off bytes another thread
    // already landed.
    //
    // The part file and its ".state" sidecar survive failures, rest mode and
    // shutdowns, so the next run resumes per partition.
    // -----------------------------------------------------------------------

    // The server payload heap is small: a 1 MB queue-piece malloc fails once
    // two workers hold their 1 MB staging buffers (plus their client read
    // buffers), so the pipeline chunks stay small and each worker may queue
    // only one piece. Peak pipeline memory is then two chunks per worker
    // (one staging buffer, one queued piece) instead of three 1 MB chunks.
    #define PARALLEL_DOWNLOAD_CHUNK_SIZE (128 * 1024)
    #define PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD 1

    // Resume sidecar format. The version, partition count and file size must all
    // match the current configuration, otherwise the sidecar - and the part file -
    // is discarded and the download starts over.
    #define PARALLEL_STATE_MAGIC 0x455A5044u // "EZPD"
    #define PARALLEL_STATE_VERSION 1u

    // Fallback worker count and retries used when a download does not carry
    // its own (see BgDownloadThreads/BgDownloadRetries). The client uses a
    // default of 2 with a maximum of 6; the server default of 3 keeps the
    // bounded memory small on the payload heap.
    #define EZ_SERVER_PARALLEL_DOWNLOAD_THREADS 3
    #define EZ_SERVER_PARALLEL_DOWNLOAD_RETRIES 3

    struct ParallelJob
    {
        const char *src;
        std::string part_path; // target of the staggered pre-allocation
        uint64_t total_size;
        uint64_t num_parts;
        uint64_t part_size;    // partition width; the last one may be smaller
        uint64_t total_landed; // bytes written to the part file so far
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS]; // bytes landed per partition
        char error[256];  // first failure reason, for the status message
        int part_file;  // shared part-file fd
        int state_file; // shared progress sidecar fd, -1 when absent
        int retries;      // extra attempts after the first, per worker
        HostInfo host_info; // workers acquire their own pooled client from this
        BgDownloadData *item; // progress target; deque references stay valid
                              // while the download thread runs the pipeline
    };

    // One worker per partition. resume_at is the first byte still missing in
    // the partition (start + the landed prefix from the state sidecar).
    struct ParallelPartArg
    {
        ParallelJob *job;
        int index;
        uint64_t start;
        uint64_t end;
        uint64_t resume_at;
    };

    struct ParallelPendingChunk
    {
        uint64_t part;   // partition the piece belongs to
        uint64_t offset; // absolute file offset of the piece
        uint64_t size;
        char *data; // malloc'd piece buffer owned by the queue
        ParallelPendingChunk *next;
    };

    // Resume sidecar: the landed prefix of every partition.
    struct ParallelState
    {
        uint32_t magic;
        uint32_t version;
        uint32_t num_parts;
        uint32_t reserved;
        uint64_t total_size; // the file this sidecar describes
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS];
    };

    // Per-worker streaming context handed to the range sink.
    struct ParallelStreamCtx
    {
        ParallelJob *job;
        int part;
        uint64_t start;        // file offset the current attempt streams from
        uint64_t published;    // bytes of this attempt already queued for writing
        char *staging;         // PARALLEL_DOWNLOAD_CHUNK_SIZE buffer; null
                               // while a full chunk is owned by the queue
        uint64_t staging_fill;
        bool aborted;          // the consumer asked to stop (cancel or abort)
    };

    static std::mutex parallel_mutex;
    static char parallel_error[256];
    static std::mutex parallel_queue_mutex;
    static std::condition_variable parallel_queue_cv;
    static ParallelPendingChunk *parallel_queue_head = nullptr;
    static ParallelPendingChunk *parallel_queue_tail = nullptr;
    static uint64_t parallel_queue_count = 0;
    static uint64_t parallel_queue_cap = 0;
    static std::atomic<bool> parallel_abort{false};

    // Staggered pre-allocation coordinator. The part file is only ever grown
    // (zero-filled up to a partition's start offset), never shrunk, and the
    // writer keeps allocated in step with its writes under the same lock, so
    // a late extension can never shrink the file underneath landed data.
    static std::mutex parallel_alloc_mutex;
    static uint64_t parallel_allocated = 0;

    // Workers that have not finished yet. The writer exits when the queue is
    // empty and no worker is left to feed it, even if the file is incomplete.
    static std::atomic<int> parallel_workers_remaining{0};

    // Workers that managed to reach the source at all. When none did, the
    // caller leaves the item untouched for the next pass instead of counting
    // an attempt - the old single-stream path did the same on acquire failure.
    static std::atomic<int> parallel_workers_acquired{0};

    // The partitioned pipeline (queue, abort flag, allocator) is one global
    // instance, so this lock is held for the whole run of a parallel
    // download. The download thread is the only caller today, but the lock
    // keeps that true by construction.
    static std::mutex parallel_job_mutex;

    // True when the job should stop: process shutdown or rest mode. Worker
    // threads poll this instead of owning an activity like the client does.
    static bool ParallelStopped()
    {
        return stop_download || in_rest_mode;
    }

    static void ParallelJobError(ParallelJob *job, const char *fmt, ...)
    {
        std::lock_guard<std::mutex> lk(parallel_mutex);
        if (job->error[0] == '\0')
        {
            va_list args;
            va_start(args, fmt);
            vsnprintf(job->error, sizeof(job->error), fmt, args);
            va_end(args);
        }
    }

    // Stops the pipeline and wakes every thread waiting on the queue.
    static void ParallelStop()
    {
        parallel_abort = true;
        parallel_queue_mutex.lock();
        parallel_queue_cv.notify_all();
        parallel_queue_mutex.unlock();
    }

    // Feeds the deque item with the aggregate landed count, so
    // /get_download_state shows one progress bar for the whole file instead
    // of per-worker counts. Same unlocked uint64 pattern the single-stream
    // path already uses for bytes_transfered.
    static void ParallelReportProgress(ParallelJob *job)
    {
        if (job->item != nullptr)
            job->item->bytes_transfered = job->total_landed;
    }

    // Coordinator: extends the part file so that target is inside it. It only
    // ever grows the file (never shrinks it) and is serialized with the
    // writer's piece writes under the same lock, so parallel_allocated always
    // equals the true file size. truncate() zero-fills the new tail, which is
    // what keeps the not-yet-landed regions free of garbage on any filesystem.
    static bool ParallelEnsureAllocated(ParallelJob *job, uint64_t target)
    {
        std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
        if (target <= parallel_allocated)
            return true;

        if (FS::SetSize(job->part_path, target) != 0)
        {
            return false;
        }

        parallel_allocated = target;
        return true;
    }

    // Publishes one piece to the FIFO write queue, blocking while the queue is
    // at capacity so download memory stays bounded. Pieces do not have to be
    // published in order: the writer lands each piece at its absolute offset.
    // Takes ownership of data (the worker's staging buffer) and frees it when
    // the piece is not queued; the writer frees it once landed. Returns false
    // when the piece was not queued (the job is stopping, or memory ran out);
    // the caller then stops the transfer.
    static bool ParallelPublish(ParallelJob *job, uint64_t part, uint64_t offset,
                                char *data, uint64_t size)
    {
        // Allocate outside the queue lock so an out-of-memory stop does not
        // re-enter the queue mutex through ParallelStop().
        ParallelPendingChunk *node = (ParallelPendingChunk *)malloc(sizeof(ParallelPendingChunk));
        if (node == nullptr)
        {
            free(data);
            ParallelJobError(job, "worker out of memory (queue piece)");
            ParallelStop();
            return false;
        }

        {
            std::unique_lock<std::mutex> lk(parallel_queue_mutex);
            while (parallel_queue_count >= parallel_queue_cap && !parallel_abort && !ParallelStopped())
                parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

            if (parallel_abort || ParallelStopped())
            {
                // Job stopping: the piece was never queued, so drop it here.
                free(data);
                free(node);
                return false;
            }

            node->part = part;
            node->offset = offset;
            node->size = size;
            node->data = data;
            node->next = nullptr;
            if (parallel_queue_tail != nullptr)
                parallel_queue_tail->next = node;
            else
                parallel_queue_head = node;
            parallel_queue_tail = node;
            parallel_queue_count++;
            parallel_queue_cv.notify_all();
        }
        return true;
    }

    // Range sink: stages received bytes and publishes each finished
    // PARALLEL_DOWNLOAD_CHUNK_SIZE piece. Blocking here while the queue is
    // full is the backpressure - the transfer stalls reading the socket,
    // which throttles the connection instead of buffering in memory. Every
    // server client honors a false return and aborts the transfer, which is
    // how a stop propagates into the in-flight request.
    static bool ParallelSinkWrite(void *ctxp, const char *data, size_t len)
    {
        ParallelStreamCtx *ctx = (ParallelStreamCtx *)ctxp;
        const char *src = data;
        uint64_t remaining = len;

        if (parallel_abort || ParallelStopped())
        {
            ctx->aborted = true;
            return false;
        }

        while (remaining > 0)
        {
            if (ctx->staging == nullptr)
            {
                ctx->staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
                if (ctx->staging == nullptr)
                {
                    ParallelJobError(ctx->job, "worker %d out of memory (staging)", ctx->part);
                    ParallelStop();
                    ctx->aborted = true;
                    return false;
                }
                ctx->staging_fill = 0;
            }

            uint64_t take = MIN((uint64_t)PARALLEL_DOWNLOAD_CHUNK_SIZE - ctx->staging_fill, remaining);
            memcpy(ctx->staging + ctx->staging_fill, src, (size_t)take);
            ctx->staging_fill += take;
            src += take;
            remaining -= take;

            if (ctx->staging_fill == PARALLEL_DOWNLOAD_CHUNK_SIZE)
            {
                // Hand the full staging buffer to the queue and let the writer
                // own it from here; the next bytes allocate a fresh one.
                char *full = ctx->staging;
                ctx->staging = nullptr;
                ctx->staging_fill = 0;
                if (!ParallelPublish(ctx->job, (uint64_t)ctx->part, ctx->start + ctx->published,
                                     full, PARALLEL_DOWNLOAD_CHUNK_SIZE))
                {
                    ctx->aborted = true;
                    return false;
                }
                ctx->published += PARALLEL_DOWNLOAD_CHUNK_SIZE;
            }
        }

        return true;
    }

    // Worker body: streams one partition through its range request and
    // publishes the pieces. Runs under ParallelPartThread, which accounts for
    // the worker slot on the way out.
    static void ParallelPartRun(ParallelPartArg *arg)
    {
        ParallelJob *job = arg->job;

        // Nothing to do for a partition beyond the file size, or one the
        // state sidecar already fully landed.
        if (arg->resume_at >= arg->end)
            return;

        // Staggered pre-allocation: extend the part file up to this
        // partition's start offset before any connection is opened, so the
        // range request never idles while the disk zero-fills. The
        // coordinator only grows the file, so extensions running out of
        // order are harmless.
        if (!ParallelEnsureAllocated(job, arg->start))
        {
            ParallelJobError(job, "part %d: cannot pre-allocate to %llu: %s",
                             arg->index, (unsigned long long)arg->start, strerror(errno));
            ParallelStop();
            return;
        }

        // The pool hands a client out exclusively, so this worker owns its
        // connection for the whole partition and returns it when done. The
        // pool creates fresh connections when none is idle.
        RemoteClient *client = AcquireRemoteClient(job->host_info, true);
        if (client == nullptr)
        {
            // This partition cannot be downloaded; the job ends incomplete
            // and the part file stays behind for the next resume.
            ParallelJobError(job, "no connection available for worker %d", arg->index);
            return;
        }
        parallel_workers_acquired.fetch_add(1);
        // Several workers run at once: keep the per-connection read buffer
        // small so the bounded memory stays bounded.
        client->SetReadBufferSize(DOWNLOAD_READ_BUFFER_SIZE);

        const int attempts = job->retries + 1;
        uint64_t next_offset = arg->resume_at;
        bool streamed = false;

        for (int attempt = 0; attempt < attempts && !streamed; attempt++)
        {
            if (ParallelStopped() || parallel_abort)
                break;

            ParallelStreamCtx ctx;
            ctx.job = job;
            ctx.part = arg->index;
            ctx.start = next_offset;
            ctx.published = 0;
            ctx.staging = nullptr;
            ctx.staging_fill = 0;
            ctx.aborted = false;

            DataSink sink;
            sink.write = [&ctx](const char *data, size_t data_len)
            {
                return ParallelSinkWrite(&ctx, data, data_len);
            };
            sink.is_writable = [&ctx]()
            {
                return !ctx.aborted;
            };

            int range_ret = client->GetRange(job->src, sink, arg->end - next_offset, next_offset);
            if (range_ret == 1 &&
                !ctx.aborted && !ParallelStopped() && !parallel_abort)
            {
                // Publish the tail piece; it is partial only at the file end.
                if (ctx.staging != nullptr && ctx.staging_fill > 0)
                {
                    char *tail = ctx.staging;
                    ctx.staging = nullptr;
                    if (ParallelPublish(job, (uint64_t)arg->index, ctx.start + ctx.published,
                                        tail, ctx.staging_fill))
                        streamed = true;
                }
                else
                {
                    // The range ended on a chunk boundary (or was empty):
                    // nothing partial is left to publish.
                    free(ctx.staging);
                    ctx.staging = nullptr;
                    streamed = true;
                }
                break;
            }

            if (ctx.aborted || ParallelStopped() || parallel_abort)
            {
                free(ctx.staging);
                ctx.staging = nullptr;
                break; // cancelled or aborted, not a transfer failure
            }

            // Retry: drop the partial tail; full chunks were already queued.
            free(ctx.staging);
            ctx.staging = nullptr;

            ParallelJobError(job, "part %d at %llu: %s",
                             arg->index, (unsigned long long)next_offset, client->LastResponse());
            if (attempt + 1 < attempts)
            {
                // Cancel-aware backoff: the stop flag ends the wait early
                // instead of sleeping the full second.
                for (int slice = 0; slice < 10; slice++)
                {
                    if (ParallelStopped() || parallel_abort)
                        break;
                    usleep(100000);
                }
            }

            // Resume after the last piece that reached the queue; the writer
            // still lands those pieces, so the retry only covers the gap.
            next_offset = ctx.start + ctx.published;
        }

        ReleaseRemoteClient(client, streamed);
    }

    static void *ParallelPartThread(void *argp)
    {
        ParallelPartRun((ParallelPartArg *)argp);

        // Account for this worker before waking the writer: once the queue is
        // empty and no worker is left, the job cannot finish any further.
        parallel_workers_remaining.fetch_sub(1);
        std::lock_guard<std::mutex> lk(parallel_queue_mutex);
        parallel_queue_cv.notify_all();
        return nullptr;
    }

    // Consumer: lands pieces as they arrive, in any order. Each piece is
    // written at its absolute offset under the allocation coordinator lock,
    // which keeps the allocated size in step with the writes so a staggered
    // pre-allocation can never shrink the file underneath landed data.
    static void *ParallelWriterThread(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        ParallelState state;
        state.magic = PARALLEL_STATE_MAGIC;
        state.version = PARALLEL_STATE_VERSION;
        state.num_parts = (uint32_t)job->num_parts;
        state.reserved = 0;
        state.total_size = job->total_size;

        while (true)
        {
            ParallelPendingChunk *node = nullptr;
            {
                std::unique_lock<std::mutex> lk(parallel_queue_mutex);
                while (!parallel_abort && !ParallelStopped() &&
                       job->total_landed < job->total_size &&
                       parallel_queue_head == nullptr &&
                       parallel_workers_remaining.load() > 0)
                    parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

                if (parallel_abort || ParallelStopped() || job->total_landed >= job->total_size)
                    break;
                if (parallel_queue_head == nullptr)
                    break; // no worker left and nothing queued: job stays incomplete

                // Plain FIFO: pieces may land out of order; each write is
                // self-contained at its own offset.
                node = parallel_queue_head;
                parallel_queue_head = node->next;
                if (parallel_queue_head == nullptr)
                    parallel_queue_tail = nullptr;
                parallel_queue_count--;
                // A slot just opened: workers blocked in ParallelPublish can
                // continue.
                parallel_queue_cv.notify_all();
            }

            uint64_t offset = node->offset;
            uint64_t size = node->size;

            bool wrote = false;
            {
                std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
                wrote = (FS::Seek(job->part_file, offset) == (int64_t)offset) &&
                        ((uint64_t)FS::Write(job->part_file, node->data, (uint32_t)size) == size);
                if (wrote)
                {
                    // write() is unbuffered: once the piece write returns,
                    // the bytes are in the kernel, so the sidecar rewrite
                    // below can claim them without a flush in between (the
                    // ps4 pipeline relied on the same property).
                    if (offset + size > parallel_allocated)
                        parallel_allocated = offset + size;
                }
            }

            if (!wrote)
            {
                ParallelJobError(job, "piece at %llu: write failed: %s",
                                 (unsigned long long)offset, strerror(errno));
                free(node->data);
                free(node);
                ParallelStop();
                break;
            }

            // Within a partition pieces arrive in stream order and the queue
            // is FIFO, so the landed count is always a contiguous prefix.
            job->landed[node->part] = offset + size - node->part * job->part_size;
            job->total_landed += size;

            ParallelReportProgress(job);

            if (job->state_file >= 0)
            {
                // Rewrite the whole sidecar; a torn write would only cost a
                // resume, never data.
                memcpy(state.landed, job->landed, sizeof(state.landed));
                FS::Seek(job->state_file, 0);
                FS::Write(job->state_file, &state, (uint32_t)sizeof(state));
            }

            free(node->data);
            free(node);

            // The queue just shrank: workers blocked for room can publish.
            parallel_queue_mutex.lock();
            parallel_queue_cv.notify_all();
            parallel_queue_mutex.unlock();
        }

        // Drop anything still queued so no piece buffer leaks (abort/stop
        // paths; on a clean finish the queue is already empty).
        {
            std::unique_lock<std::mutex> lk(parallel_queue_mutex);
            ParallelPendingChunk *node = parallel_queue_head;
            while (node != nullptr)
            {
                ParallelPendingChunk *next = node->next;
                free(node->data);
                free(node);
                node = next;
            }
            parallel_queue_head = nullptr;
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
        }
        return nullptr;
    }

    static std::string PartialPath(const std::string &path)
    {
        return path + ".part";
    }

    // The old single-stream path downloaded into "<dest>.tmp". Migrate a
    // leftover one onto the ".part" name so its contiguous prefix can be
    // remapped onto the partitions instead of starting over.
    static void MigrateLegacyTmpFile(const std::string &dest_path)
    {
        std::string tmp = dest_path + ".tmp";
        std::string part = PartialPath(dest_path);
        if (FS::FileExists(tmp) && !FS::FileExists(part))
            FS::Rename(tmp, part);
    }

    // Effective worker count for one download: the client-provided value when
    // set, otherwise the server default, clamped to the supported range.
    static int BgDownloadThreads(const BgDownloadData &item)
    {
        int num_threads = item.num_of_threads > 0 ? item.num_of_threads
                                                  : EZ_SERVER_PARALLEL_DOWNLOAD_THREADS;
        if (num_threads < 1)
            num_threads = 1;
        if (num_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            num_threads = MAX_PARALLEL_DOWNLOAD_THREADS;
        return num_threads;
    }

    // Effective per-worker retry count for one download: the client-provided
    // value when set (0 means "no retries"), otherwise the server default.
    static int BgDownloadRetries(const BgDownloadData &item)
    {
        int retries = item.retries >= 0 ? item.retries : EZ_SERVER_PARALLEL_DOWNLOAD_RETRIES;
        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;
        return retries;
    }

    // Downloads into "<dest>.part" and resumes from its current size when a
    // previous attempt was interrupted. The partial file is kept on failure.
    // Used when the file size is unknown or the parallel pipeline could not
    // start. Returns 1 on success, 0 on failure or stop, and 2 when no
    // connection could be established at all - the caller then leaves the
    // item untouched for the next pass instead of counting an attempt.
    static int DownloadFileResumable(BgDownloadData &item)
    {
        std::string dest_path = item.dest_path;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";

        MigrateLegacyTmpFile(dest_path);

        // A .state sidecar means the part file came from the parallel
        // downloader: pieces land out of order and the file is pre-allocated,
        // so its size is not a resume offset. When the sidecar says every
        // partition landed, the file is really complete and only the final
        // rename is missing - finish it instead of downloading again.
        // Otherwise the pair cannot be trusted: discard both and start over.
        if (FS::FileExists(state_path))
        {
            bool complete = false;
            ParallelState st;
            memset(&st, 0, sizeof(st));
            if (FS::GetSize(state_path) == (int64_t)sizeof(ParallelState))
            {
                int fd = FS::OpenRead(state_path);
                if (fd >= 0)
                {
                    if (FS::Read(fd, &st, (uint32_t)sizeof(ParallelState)) == (int)sizeof(ParallelState) &&
                        st.magic == PARALLEL_STATE_MAGIC &&
                        st.version == PARALLEL_STATE_VERSION &&
                        st.total_size == item.file_size &&
                        st.num_parts >= 1 &&
                        st.num_parts <= MAX_PARALLEL_DOWNLOAD_THREADS)
                    {
                        bool valid = true;
                        uint64_t sum = 0;
                        uint64_t side_part_size = (item.file_size + st.num_parts - 1) / st.num_parts;
                        for (uint32_t i = 0; i < st.num_parts; i++)
                        {
                            uint64_t pstart = (uint64_t)i * side_part_size;
                            uint64_t pend = MIN(pstart + side_part_size, item.file_size);
                            uint64_t psize = pend > pstart ? pend - pstart : 0;
                            if (st.landed[i] > psize)
                            {
                                valid = false;
                                break;
                            }
                            sum += st.landed[i];
                        }
                        complete = valid && sum == item.file_size &&
                                   FS::GetSize(part) == (int64_t)item.file_size;
                    }
                    FS::Close(fd);
                }
            }

            if (complete)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                if (ret)
                    FS::Rm(state_path);
                return ret;
            }

            FS::Rm(state_path);
            FS::Rm(part);
        }

        int attempts = BgDownloadRetries(item) + 1;
        bool ever_connected = false;

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (ParallelStopped())
                return 0;

            RemoteClient *client = AcquireRemoteClient(item.host_info, true);
            if (client == nullptr)
            {
                if (attempt + 1 < attempts)
                    sleep(1);
                continue;
            }
            ever_connected = true;
            client->SetReadBufferSize(DOWNLOAD_READ_BUFFER_SIZE);

            int64_t existing = FS::GetSize(part);
            uint64_t offset = existing > 0 ? (uint64_t)existing : 0;
            if (item.file_size > 0 && offset > item.file_size)
            {
                // The remote size changed or an earlier server ignored the
                // range request. Start over rather than keep bad data.
                FS::Rm(part);
                offset = 0;
            }

            if (item.file_size > 0 && offset == item.file_size)
            {
                // A complete prefix that never got renamed: finish the job.
                ReleaseRemoteClient(client, true);
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                return ret;
            }

            FS::MkDirs(dest_path, true);

            g_bytes_transfered = &(item.bytes_transfered);
            if (item.host_info.type == CLIENT_TYPE_FTP)
            {
                FtpClient *ftpclient = (FtpClient *)client;
                g_dl_offset = offset;
                ftpclient->SetCallbackBytes(1);
                ftpclient->SetCallbackXferFunction(DownloadFtpCallback);
            }

            int ret = client->Get(part, item.src_path.c_str(), offset);
            bool done = (ret == 1) &&
                        (item.file_size == 0 || FS::GetSize(part) == (int64_t)item.file_size);

            if (done)
            {
                ReleaseRemoteClient(client, true);
                int result = FS::Move(part, dest_path) ? 1 : 0;
                return result;
            }

            ReleaseRemoteClient(client, false);

            if (ParallelStopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                // Cancel-aware backoff in 100 ms slices.
                for (int slice = 0; slice < 10 && !ParallelStopped(); slice++)
                    usleep(100000);
            }
        }

        if (!ever_connected)
            return 2;
        return 0;
    }

    // Downloads item.file_size bytes into "<dest>.part" through
    // EZ_SERVER_PARALLEL_DOWNLOAD_THREADS partitioned range streams. The part
    // file and its ".state" sidecar survive failures and cancellations so the
    // next run resumes per partition. Returns 1 when the file completed and
    // was renamed, 0 when it failed or was stopped (the part file stays behind
    // for the next resume), and 2 when no worker could reach the source at
    // all - the caller then leaves the item untouched for the next pass.
    static int DownloadFileParallel(BgDownloadData &item)
    {
        std::string dest_path = item.dest_path;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";
        uint64_t total_size = item.file_size;

        int num_threads = BgDownloadThreads(item);
        int retries = BgDownloadRetries(item);

        const uint64_t part_size = (total_size + (uint64_t)num_threads - 1) / (uint64_t)num_threads;

        // The pipeline is a single global instance. A second concurrent
        // parallel download queues here instead of racing on the shared
        // state. Stopped while queued: stop quietly.
        while (!parallel_job_mutex.try_lock())
        {
            if (ParallelStopped())
                return 0;
            usleep(250000);
        }
        std::lock_guard<std::mutex> pipeline_lock(parallel_job_mutex, std::adopt_lock);

        parallel_error[0] = '\0';
        parallel_workers_acquired.store(0);

        MigrateLegacyTmpFile(dest_path);

        FS::MkDirs(dest_path, true);

        // Read the resume sidecar. It is only trusted when it matches the
        // current layout (magic, version, partition count, file size) and
        // the part file still holds every landed byte. A sidecar from a
        // different layout describes out-of-order data and is dropped with
        // the part file; a part file without any sidecar can only be the
        // contiguous prefix the single-stream resumable path leaves behind,
        // so it is remapped onto the current partitions instead.
        ParallelState st;
        memset(&st, 0, sizeof(st));
        bool resume = false;
        bool sidecar_present = false;
        uint64_t state_sum = 0;

        if (FS::FileExists(state_path))
        {
            sidecar_present = true;
            if (FS::GetSize(state_path) == (int64_t)sizeof(ParallelState))
            {
                int fd = FS::OpenRead(state_path);
                if (fd >= 0)
                {
                    if (FS::Read(fd, &st, (uint32_t)sizeof(ParallelState)) == (int)sizeof(ParallelState) &&
                        st.magic == PARALLEL_STATE_MAGIC &&
                        st.version == PARALLEL_STATE_VERSION &&
                        st.num_parts == (uint32_t)num_threads &&
                        st.total_size == total_size)
                    {
                        bool valid = true;
                        uint64_t max_end = 0;
                        for (int i = 0; i < num_threads; i++)
                        {
                            uint64_t pstart = (uint64_t)i * part_size;
                            uint64_t pend = MIN(pstart + part_size, total_size);
                            uint64_t psize = pend > pstart ? pend - pstart : 0;
                            if (st.landed[i] > psize)
                            {
                                valid = false;
                                break;
                            }
                            state_sum += st.landed[i];
                            if (pstart + st.landed[i] > max_end)
                                max_end = pstart + st.landed[i];
                        }

                        int64_t part_size_on_disk = FS::GetSize(part);
                        if (valid && state_sum == total_size && part_size_on_disk == (int64_t)total_size)
                        {
                            // Every piece landed before the previous run renamed
                            // it: finish the job.
                            FS::Close(fd);
                            int ret = FS::Move(part, dest_path) ? 1 : 0;
                            if (ret)
                                FS::Rm(state_path);
                            return ret;
                        }

                        resume = valid && state_sum < total_size && part_size_on_disk >= (int64_t)max_end;
                    }
                    FS::Close(fd);
                }
            }
        }

        if (!resume && !sidecar_present)
        {
            // The thread count changed since the last run (e.g. 1 -> 2). The
            // part file is a contiguous prefix from the resumable path: map
            // its landed bytes onto the new partitions, so the ones already
            // complete are skipped and only the trailing ones stream.
            int64_t on_disk = FS::GetSize(part);
            if (on_disk == (int64_t)total_size)
            {
                // A complete prefix that never got renamed: finish the job.
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                return ret;
            }

            if (on_disk > 0 && (uint64_t)on_disk < total_size)
            {
                st.magic = PARALLEL_STATE_MAGIC;
                st.version = PARALLEL_STATE_VERSION;
                st.num_parts = (uint32_t)num_threads;
                st.total_size = total_size;
                for (int i = 0; i < num_threads; i++)
                {
                    uint64_t pstart = (uint64_t)i * part_size;
                    uint64_t pend = MIN(pstart + part_size, total_size);
                    uint64_t psize = pend > pstart ? pend - pstart : 0;
                    int64_t landed_here = on_disk - (int64_t)pstart;
                    st.landed[i] = landed_here > 0 ? (uint64_t)MIN((int64_t)psize, landed_here) : 0;
                    state_sum += st.landed[i];
                }

                // From here on the sidecar must exist: without it a later run
                // could not tell this file apart from out-of-order data. If
                // it cannot be written, fall through to the fresh start,
                // which discards the part file too.
                int sfd = FS::Create(state_path);
                if (sfd >= 0)
                {
                    FS::Write(sfd, &st, (uint32_t)sizeof(st));
                    FS::Close(sfd);
                    resume = true;
                }
            }
            // No part file, or one larger than the file: the fresh start
            // below discards it and begins over.
        }

        int part_file = -1;
        if (resume)
        {
            part_file = FS::OpenUpdate(part);
            if (part_file < 0)
            {
                // A leftover file that cannot even be opened is discarded and
                // the download starts over.
                FS::Rm(state_path);
                FS::Rm(part);
                resume = false;
            }
        }

        if (!resume)
        {
            FS::Rm(state_path);
            FS::Rm(part);
            memset(&st, 0, sizeof(st));

            part_file = FS::Create(part);
            if (part_file < 0)
            {
                // The filesystem would not hold a new file. Fall back to the
                // single-stream resumable download.
                return DownloadFileResumable(item);
            }

            // Write the zeroed state file.
            // The sidecar is required: a part file without one cannot be
            // told apart from out-of-order data by a later run, so without
            // it the parallel path is abandoned.
            st.magic = PARALLEL_STATE_MAGIC;
            st.version = PARALLEL_STATE_VERSION;
            st.num_parts = (uint32_t)num_threads;
            st.total_size = total_size;
            int sfd = FS::Create(state_path);
            if (sfd < 0)
            {
                FS::Close(part_file);
                FS::Rm(part);
                return DownloadFileResumable(item);
            }
            FS::Write(sfd, &st, (uint32_t)sizeof(st));
            FS::Close(sfd);
        }

        int state_file = FS::OpenUpdate(state_path);
        if (state_file < 0)
        {
            // Same reason as above: never leave a part file whose layout
            // cannot be verified later.
            FS::Close(part_file);
            FS::Rm(state_path);
            FS::Rm(part);
            return DownloadFileResumable(item);
        }

        uint64_t already = resume ? state_sum : 0;

        if (already > 0)
            Util::RichNotify(item.id, "Resuming %s at %.2f MB",
                             dest_path.c_str(), already / (1024.0 * 1024.0));

        {
            int64_t on_disk = FS::GetSize(part);
            std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
            parallel_allocated = on_disk > 0 ? (uint64_t)on_disk : 0;
        }

        parallel_abort = false;
        parallel_workers_remaining.store(num_threads);

        {
            std::lock_guard<std::mutex> lk(parallel_queue_mutex);
            parallel_queue_head = nullptr;
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
            parallel_queue_cap = (uint64_t)num_threads * PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD;
        }

        ParallelJob job;
        job.src = item.src_path.c_str();
        job.part_path = part;
        job.total_size = total_size;
        job.num_parts = (uint64_t)num_threads;
        job.part_size = part_size;
        job.total_landed = already;
        memcpy(job.landed, st.landed, sizeof(job.landed));
        job.error[0] = '\0';
        job.part_file = part_file;
        job.state_file = state_file;
        job.retries = retries;
        job.host_info = item.host_info;
        job.item = &item;

        ParallelReportProgress(&job);

        // One writer lands pieces as they arrive, in any order; one worker
        // per partition streams its range and publishes the pieces.
        pthread_t writer_thread;
        int writer_res = pthread_create(&writer_thread, NULL, ParallelWriterThread, &job);
        bool writer_ok = (writer_res == 0);
        if (!writer_ok)
        {
            // Without the writer nothing can be landed. Fall back to the
            // single-stream resumable download. The part file must go too:
            // pieces land out of order, so it is not a valid prefix for the
            // single-stream resume path.
            FS::Close(part_file);
            if (state_file >= 0)
                FS::Close(state_file);
            FS::Rm(state_path);
            FS::Rm(part);
            return DownloadFileResumable(item);
        }

        ParallelPartArg args[MAX_PARALLEL_DOWNLOAD_THREADS];
        pthread_t thread_ids[MAX_PARALLEL_DOWNLOAD_THREADS];
        int num_workers = 0;
        for (int i = 0; i < num_threads; i++)
        {
            args[i].job = &job;
            args[i].index = i;
            args[i].start = (uint64_t)i * part_size;
            args[i].end = MIN(args[i].start + part_size, total_size);
            args[i].resume_at = args[i].start + job.landed[i];

            // Claim the worker slot before the thread can run, so a worker
            // that fails to start is still accounted for.
            int res = pthread_create(&thread_ids[num_workers], NULL, ParallelPartThread, &args[i]);
            if (res != 0)
            {
                ParallelJobError(&job, "failed to start worker %d", i);
                parallel_workers_remaining.fetch_sub(1);
                std::lock_guard<std::mutex> lk(parallel_queue_mutex);
                parallel_queue_cv.notify_all();
                continue;
            }
            num_workers++;
        }

        // Workers stop once their partition is streamed or the job aborts;
        // the writer stops once every piece has landed, the job aborts, or no
        // worker is left to feed it.
        for (int i = 0; i < num_workers; i++)
            pthread_join(thread_ids[i], NULL);
        pthread_join(writer_thread, NULL);

        FS::Close(part_file);
        if (state_file >= 0)
            FS::Close(state_file);

        bool all_done = (job.total_landed == total_size) && !ParallelStopped();

        if (all_done)
        {
            int ret = FS::Move(part, dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state_path);
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first missing piece of each partition.
        if (job.error[0] != '\0')
            snprintf(parallel_error, sizeof(parallel_error), "%s", job.error);

        // Nobody even reached the source: leave the item for the next pass
        // without counting an attempt, like the old acquire-failure path.
        if (parallel_workers_acquired.load() == 0 && !ParallelStopped())
            return 2;

        return 0;
    }

    // Routes one background download to the parallel pipeline when the file
    // size is known, and to the single-stream resumable path otherwise.
    static int DownloadBgFile(BgDownloadData &item)
    {
        if (item.file_size > 0 && BgDownloadThreads(item) > 1)
            return DownloadFileParallel(item);
        return DownloadFileResumable(item);
    }

    void *DownloadFilesThread(void *argp)
    {
        while (!stop_download)
        {
            // Wait while paused (e.g. during rest mode)
            pthread_mutex_lock(&download_pause_mutex);
            while (in_rest_mode && !stop_download)
            {
                pthread_cond_wait(&download_pause_cond, &download_pause_mutex);
            }
            pthread_mutex_unlock(&download_pause_mutex);

            if (stop_download)
                break;

            // Apply history clears from the previous pass.
            bool removed_any = false;
            for (std::deque<BgDownloadData>::iterator it = bg_download_list.begin(); it != bg_download_list.end();)
            {
                if (it->remove_requested)
                {
                    it = bg_download_list.erase(it);
                    removed_any = true;
                }
                else
                {
                    ++it;
                }
            }
            if (removed_any)
                CONFIG::SaveBgDownloadData();

            for (size_t i = 0; i < bg_download_list.size(); i++)
            {
                BgDownloadData &item = bg_download_list[i];

                if (bg_download_list[i].state == STATE_PENDING)
                {
                    Util::RichNotify(item.id, "Started download %s", item.dest_path.c_str());

                    item.state = STATE_DOWNLOADING;
                    CONFIG::SaveBgDownloadData();

                    int ret = DownloadBgFile(item);
                    if (ret == 1)
                    {
                        item.state = STATE_SUCCESS;
                        Util::RichNotify(item.id, "Completed download %s", item.dest_path.c_str());
                    }
                    else if (ret == 0 && !ParallelStopped())
                    {
                        // A real failure: mark it and back off. The part file
                        // and sidecar stay behind so the next pass resumes.
                        item.state = STATE_FAILED;
                        Util::RichNotify(item.id, "Failed to download %s", item.dest_path.c_str());
                    }
                    // ret == 2: the source could not be reached at all; leave
                    // the item as-is for the next pass, without an attempt.

                    CONFIG::SaveBgDownloadData();

                    if (ret != 1)
                    {
                        if (ParallelStopped())
                            break; // rest mode or shutdown: stop the pass quietly
                        sleep(5);
                        break;
                    }
                }
                else if (item.state == STATE_DOWNLOADING || item.state == STATE_RESUMED ||
                         (item.state == STATE_FAILED && item.failed_attempts < 5))
                {
                    // Resume an interrupted download. The sidecar decides how
                    // much of the file already landed; the part file is kept
                    // across failures so the next pass continues from it.
                    Util::RichNotify(item.id, "Resuming download %s", item.dest_path.c_str());

                    item.state = STATE_RESUMED;
                    CONFIG::SaveBgDownloadData();

                    int ret = DownloadBgFile(item);
                    if (ret == 1)
                    {
                        item.state = STATE_SUCCESS;
                        Util::RichNotify(item.id, "Completed download %s", item.dest_path.c_str());
                    }
                    else if (ret == 0 && !ParallelStopped())
                    {
                        item.state = STATE_FAILED;
                        item.failed_attempts++;
                        Util::RichNotify(item.id, "Failed to download %s. Attempt %d", item.dest_path.c_str(), item.failed_attempts);
                    }

                    CONFIG::SaveBgDownloadData();

                    if (ret != 1)
                    {
                        if (ParallelStopped())
                            break; // rest mode or shutdown: stop the pass quietly
                        sleep(item.failed_attempts * 5);
                        break;
                    }
                }
            }

            sleep(1);
        }

        return nullptr;
    }

    void *ServerThread(void *argp)
    {
        svr->Get("/", [&](const Request &req, Response &res)
        {
            res.set_redirect("/index.html");
        });

        svr->Post("/store_bg_install_data", [&](const Request &req, Response &res)
        {
            const char *hash_param;

            json_object *jobj = json_tokener_parse(req.body.c_str());
            JsonObjectRef jobj_ref(jobj);

            if (jobj != nullptr)
            {

                PackageInstallData pkg_data;
                std::string hash = JsonGetString(jobj, "hash");
                pkg_data.host_info.url = JsonGetString(jobj, "url");
                pkg_data.host_info.username = JsonGetString(jobj, "username");
                pkg_data.host_info.password = JsonGetString(jobj, "password");
                pkg_data.path = JsonGetString(jobj, "path");
                pkg_data.host_info.http_server_type = JsonGetString(jobj, "http_server_type");
                pkg_data.host_info.referer = JsonGetString(jobj, "referer");
                pkg_data.timestamp = Util::GetTick();
                pkg_data.host_info.type = json_object_get_int(json_object_object_get(jobj, "type"));
                pkg_data.size = json_object_get_uint64(json_object_object_get(jobj, "file_size"));

                if (pkg_data.host_info.url.empty() || hash.empty())
                {
                    bad_request(res, "Required url_param or hash parameter missing");
                    return;
                }

                CONFIG::AddPackageInstallHostData(hash, pkg_data);
                CONFIG::SavePackageInstallHostData();
            }
        });

        svr->Get("/bg_install/(.*)", [&](const Request &req, Response &res)
        {
            std::string hash = req.matches[1];
            // Holds a reference to the entry for the whole request, so a
            // concurrent /store_bg_install_data cannot free it under us.
            std::shared_ptr<PackageInstallData> pkg_host_data = CONFIG::GetPackageInstallHostData(hash);
            RemoteClient *tmp_client;

            if (pkg_host_data == nullptr)
            {
                failed(res, 500, "Cannot resume background install of " + hash + ". Host data not found.");
                return;
            }

            tmp_client = AcquireRemoteClient(pkg_host_data->host_info, true);
            if (tmp_client == nullptr)
            {
                res.status = 500;
                return;
            }

            std::string path = pkg_host_data->path;

            res.status = 206;
                
            res.set_content_provider(
                pkg_host_data->size, "application/octet-stream",
                [tmp_client, path](size_t offset, size_t length, DataSink &sink) {
                    int ret;
                    ret = tmp_client->GetRange(path, sink, length, offset);
                    return (ret==1);
                },
                [tmp_client](bool success) {
                    ReleaseRemoteClient(tmp_client, success);
                });

        });

        svr->Post("/download_url", [&](const Request &req, Response &res)
        {

            json_object *jobj = json_tokener_parse(req.body.c_str());
            JsonObjectRef jobj_ref(jobj);

            if (jobj != nullptr)
            {
                BgDownloadData download_data;
                download_data.host_info.type = json_object_get_int(json_object_object_get(jobj, "type"));
                download_data.host_info.url = JsonGetString(jobj, "url");
                download_data.host_info.username = JsonGetString(jobj, "username");
                download_data.host_info.password = JsonGetString(jobj, "password");
                download_data.host_info.http_server_type = JsonGetString(jobj, "http_server_type");
                download_data.host_info.referer = JsonGetString(jobj, "referer");
                download_data.src_path = JsonGetString(jobj, "src_path");
                download_data.dest_path = JsonGetString(jobj, "dest_path");
                download_data.file_size = json_object_get_uint64(json_object_object_get(jobj, "size"));
                download_data.state = STATE_PENDING;
                download_data.id = json_object_get_uint64(json_object_object_get(jobj, "id"));
                download_data.bytes_transfered = 0;
                download_data.timestamp = Util::GetTick();
                download_data.failed_attempts = 0;

                // Optional per-download transfer settings. Absent fields keep
                // the -1 "not set" sentinel so the download uses the server
                // defaults instead.
                json_object *retries_obj = json_object_object_get(jobj, "retries");
                if (retries_obj != nullptr)
                    download_data.retries = json_object_get_int(retries_obj);
                json_object *threads_obj = json_object_object_get(jobj, "num_of_threads");
                if (threads_obj != nullptr)
                {
                    int threads = json_object_get_int(threads_obj);
                    // Cap the requested worker count at the server maximum.
                    if (threads > MAX_PARALLEL_DOWNLOAD_THREADS)
                        threads = MAX_PARALLEL_DOWNLOAD_THREADS;
                    download_data.num_of_threads = threads;
                }

                if (download_data.host_info.url.empty() || download_data.src_path.empty() || download_data.dest_path.empty())
                {
                    bad_request(res, "Required parameters are missing");
                    return;
                }

                CONFIG::AddBgDownloadData(download_data);
                CONFIG::SaveBgDownloadData();
            }
        });

        svr->Get("/get_download_state", [&](const Request &req, Response &res)
        {
            json_object *download_list = json_object_new_array();
            JsonObjectRef jobj_ref(download_list);

            for (int i=0; i < bg_download_list.size(); i++)
            {
                // Cleared rows stay in the deque until the download thread's next
                // pass; hide them immediately here.
                if (bg_download_list[i].remove_requested)
                    continue;

                json_object *download_item_obj = json_object_new_object();
                json_object_object_add(download_item_obj, "path", json_object_new_string(bg_download_list[i].dest_path.c_str()));
                json_object_object_add(download_item_obj, "bytes_transfered", json_object_new_uint64(bg_download_list[i].bytes_transfered));
                json_object_object_add(download_item_obj, "file_size", json_object_new_uint64(bg_download_list[i].file_size));
                json_object_object_add(download_item_obj, "state", json_object_new_int(bg_download_list[i].state));
                json_object_object_add(download_item_obj, "timestamp", json_object_new_uint64(bg_download_list[i].timestamp/1000000));
                json_object_array_add(download_list, download_item_obj);
            }
            
            const char *payload_str = json_object_to_json_string(download_list);

            res.status = 200;
            res.set_content(payload_str, "application/json");
        });

        svr->Post("/clear_download_history", [&](const Request &req, Response &res)
        {
            int removed = 0;
            for (size_t i = 0; i < bg_download_list.size(); i++)
            {
                BgDownloadData &item = bg_download_list[i];
                if (item.state == STATE_SUCCESS || (item.state == STATE_FAILED && item.failed_attempts >= 5))
                {
                    item.remove_requested = true;
                    removed++;
                }
            }

            json_object *result = json_object_new_object();
            JsonObjectRef result_ref(result);
            json_object_object_add(result, "removed", json_object_new_int(removed));
            const char *payload = json_object_to_json_string(result);
            res.status = 200;
            res.set_content(payload, "application/json");
        });

        // Launches ezRemote Client through the loader and sends the browser to it.
        svr->Get("/start_client", [&](const Request &req, Response &res)
        {
            // Already running? Do not disturb it.
            bool started = false;
            {
                httplib::Client check("127.0.0.1", ezremote_client_port);
                check.set_connection_timeout(1, 0);
                check.set_read_timeout(1, 0);
                auto result = check.Get("/version");
                started = result && result->status == 200;
            }

            if (!started)
            {
                httplib::Client kick("127.0.0.1", 9021);
                kick.set_connection_timeout(5, 0);
                kick.set_read_timeout(5, 0);
                kick.Get("/?uri=file://data/homebrew/ezremote-client/ezremote-loader.elf");
            }

            for (int attempt = 0; attempt < 15 && !started; attempt++)
            {
                sleep(1);

                httplib::Client check("127.0.0.1", ezremote_client_port);
                check.set_connection_timeout(1, 0);
                check.set_read_timeout(1, 0);
                auto result = check.Get("/version");
                if (result && result->status == 200)
                {
                    started = true;
                    break;
                }
            }

            if (!started)
            {
                res.status = 200;
                res.set_content("<html><body><p>ezRemote Client did not start. Check that the loader is running.</p></body></html>", "text/html");
                return;
            }

            // The console the browser reached us on, on the client's own port.
            std::string host = req.get_header_value("Host");
            size_t colon = host.find(':');
            if (colon != std::string::npos)
                host = host.substr(0, colon);
            if (host.empty())
                host = "127.0.0.1";

            res.set_redirect("http://" + host + ":" + std::to_string(ezremote_client_port) + "/index.html");
        });

        svr->Get("/icon0.png", [&](const Request & /*req*/, Response &res)
        {
            res.set_content(reinterpret_cast<const char *>(icon0_png), icon0_png_len, "image/png");
        });

        svr->Get("/start_client.html", [&](const Request & /*req*/, Response &res)
        {
            char version[20];
            sprintf(version, "%.2f", EZREMOTE_VERSION);

            std::string page = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>ezRemote Client</title>
<style>
  :root {
    --bg: #1b1b1c;
    --panel: #252526;
    --panel-alt: #2d2d30;
    --line: #3f3f46;
    --text: #e4e4e4;
    --muted: #979797;
    --accent: #1d97ec;
    --accent-deep: #0077c8;
    --mint: #57a64a;
    --rose: #f14c4c;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    min-height: 100dvh;
    display: grid;
    place-items: center;
    padding: 24px;
    background:
      radial-gradient(900px 500px at 50% -10%, rgba(29, 151, 236, 0.18), transparent 70%),
      var(--bg);
    color: var(--text);
    font-family: ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
  }
  .card {
    width: 100%;
    max-width: 460px;
    border: 1px solid var(--line);
    border-radius: 20px;
    background: linear-gradient(180deg, var(--panel-alt), var(--panel) 40%);
    box-shadow: 0 24px 60px rgba(0, 0, 0, 0.55), inset 0 1px 0 rgba(255, 255, 255, 0.04);
    padding: 36px 32px 32px;
    text-align: center;
  }
  .logo {
    width: 112px;
    height: 112px;
    margin: 0 auto 22px;
    display: block;
    border-radius: 24px;
    box-shadow: 0 12px 30px rgba(0, 0, 0, 0.5);
    background: var(--panel-alt);
    object-fit: cover;
  }
  .logo.fallback {
    display: grid;
    place-items: center;
    border: 1px solid var(--line);
    color: var(--accent);
    font-size: 44px;
    font-weight: 700;
  }
  h1 {
    margin: 0;
    font-size: 1.65rem;
    font-weight: 650;
    letter-spacing: -0.02em;
  }
  .subtitle {
    margin: 8px 0 0;
    font-size: 0.9rem;
    color: var(--muted);
  }
  .status {
    margin: 22px 0 0;
    display: flex;
    align-items: center;
    justify-content: center;
    gap: 8px;
    font-size: 0.82rem;
    color: var(--muted);
    min-height: 20px;
  }
  .dot {
    width: 8px;
    height: 8px;
    border-radius: 50%;
    background: var(--muted);
    transition: background 200ms ease;
  }
  .dot.on { background: var(--mint); box-shadow: 0 0 10px rgba(87, 166, 74, 0.7); }
  .dot.off { background: var(--rose); box-shadow: 0 0 10px rgba(241, 76, 76, 0.6); }
  .launch {
    margin-top: 26px;
    width: 100%;
    display: inline-flex;
    align-items: center;
    justify-content: center;
    gap: 10px;
    padding: 14px 18px;
    border: 1px solid rgba(29, 151, 236, 0.45);
    border-radius: 12px;
    background: linear-gradient(180deg, var(--accent), var(--accent-deep));
    color: #fff;
    font-size: 1rem;
    font-weight: 650;
    text-decoration: none;
    cursor: pointer;
    transition: filter 150ms ease, transform 150ms ease;
  }
  .launch:hover { filter: brightness(1.1); }
  .launch:active { transform: translateY(1px); }
  .launch[aria-disabled="true"] { opacity: 0.55; pointer-events: none; }
  .hint {
    margin: 18px 0 0;
    font-size: 0.75rem;
    color: var(--muted);
    line-height: 1.6;
  }
  .spinner {
    width: 16px;
    height: 16px;
    border-radius: 50%;
    border: 2px solid rgba(255, 255, 255, 0.35);
    border-top-color: #fff;
    animation: spin 700ms linear infinite;
  }
  @keyframes spin { to { transform: rotate(360deg); } }
</style>
</head>
<body>
  <main class="card">
    <img class="logo" src="/icon0.png" alt="ezRemote Client" onerror="this.classList.add('fallback');this.outerHTML='<div class=&quot;logo fallback&quot;>ez</div>';">
    <h1>ezRemote Client</h1>
    <p class="subtitle">ezRemote Server v{{VERSION}}</p>

    <div class="status">
      <span class="dot" id="dot"></span>
      <span id="status">Checking whether the client is running…</span>
    </div>

    <a class="launch" id="launch" href="/start_client">
      <span id="launch-label">Launch ezRemote Client</span>
    </a>

    <p class="hint">
      Starts ezRemote Client through the loader and opens its web UI.<br>
      If it is already running, you are taken straight to it.
    </p>
  </main>

  <script>
    const launch = document.getElementById("launch");
    const label = document.getElementById("launch-label");
    const dot = document.getElementById("dot");
    const status = document.getElementById("status");

    async function probe() {
      try {
        const response = await fetch(`//${location.hostname}:{{CLIENT_PORT}}/version`, { cache: "no-store" });
        const running = response.ok;
        dot.className = "dot " + (running ? "on" : "off");
        status.textContent = running ? "Client is running" : "Client is not running";
      } catch {
        dot.className = "dot off";
        status.textContent = "Client is not running";
      }
    }

    launch.addEventListener("click", () => {
      launch.setAttribute("aria-disabled", "true");
      label.innerHTML = '<span class="spinner"></span> Starting…';
      status.textContent = "Launching the client, this can take a few seconds";
    });

    probe();
    setInterval(probe, 5000);
  </script>
</body>
</html>)HTML";

            const char *marker = "{{VERSION}}";
            size_t pos = page.find(marker);
            if (pos != std::string::npos)
                page.replace(pos, strlen(marker), version);

            // The launch page probes the client's web UI directly, so it needs
            // the port the client is currently configured on rather than the
            // default baked into the template.
            const char *port_marker = "{{CLIENT_PORT}}";
            std::string port = std::to_string(ezremote_client_port);
            size_t port_pos = page.find(port_marker);
            if (port_pos != std::string::npos)
                page.replace(port_pos, strlen(port_marker), port);

            res.status = 200;
            res.set_header("Cache-Control", "no-store");
            res.set_content(page, "text/html");
        });

        svr->Get("/stop", [&](const Request & /*req*/, Response & /*res*/)
        {
            stop_server = true;
            svr->stop();
        });

        svr->Get("/version", [&](const Request & req, Response &res)
        {
            res.status = 200;
            char version[20];
            sprintf(version, "%.2f", EZREMOTE_VERSION);
            // Allows the console's web UI to probe this endpoint directly.
            res.set_header("Access-Control-Allow-Origin", "*");
            res.set_content(version, "text/plain");
        });

        svr->Post("/change_ezremote_client_port", [&](const Request & req, Response &res)
        {
            ezremote_client_port = std::stoi(req.body);
            res.status = 200;
        });

        svr->set_error_handler([](const Request & /*req*/, Response &res)
        {
            const char *fmt = "<p>Error Status: <span style='color:red;'>%d</span></p>";
            char buf[BUFSIZ];
            snprintf(buf, sizeof(buf), fmt, res.status);
            res.set_content(buf, "text/html");
        });

        /*
        svr->set_logger([](const Request &req, const Response &res)
        {
            dbglogger_log("%s", log(req, res).c_str());
        });
        */
       
        svr->set_payload_max_length(1024 * 1024 * 12);
        svr->set_tcp_nodelay(true);
        svr->set_mount_point("/", "/data/homebrew/ezremote-client/assets/");

        svr->listen("0.0.0.0", http_server_port);

        return NULL;
    }

    void PauseDownloadThread()
    {
        pthread_mutex_lock(&download_pause_mutex);
        in_rest_mode = true;
        pthread_mutex_unlock(&download_pause_mutex);
    }

    void ResumeDownloadThread()
    {
        pthread_mutex_lock(&download_pause_mutex);
        in_rest_mode = false;
        pthread_cond_signal(&download_pause_cond);
        pthread_mutex_unlock(&download_pause_mutex);
    }

    void Start()
    {
        if (svr == nullptr)
            svr = new Server();
        if (!svr->is_valid())
        {
            return;
        }

        while (!stop_server)
        {
            if (!in_rest_mode)
            {
                Util::Notify("Starting ezRemote Server %.2f on port %d", EZREMOTE_VERSION, http_server_port);
                ServerThread(nullptr);
            }

            if (!stop_server)
            {
                if (!in_rest_mode)
                {
                    delete svr;
                    svr = new Server();
                }
                else
                {
                    sleep(2);
                }
            }
        }
    }

    void Stop()
    {
        stop_server = true;
        svr->stop();
    }

    void StartDownloadThread()
    {
        pthread_create(&bg_download_thread, NULL, DownloadFilesThread, NULL);
    }

    void StopDownloadThread()
    {
        stop_download = true;
        pthread_cancel(bg_download_thread);
    }

    bool IsStarted()
    {
        httplib::Client client = httplib::Client("http://127.0.0.1:6701");
        if (auto res = client.Get("/version"))
        {
            return true;
        }
        return false;
    }
}
