// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/io/dstorage_abi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/core/sharded_counter.h"
#include "blackwall/loader/xvd_container.h"
#include "blackwall/io/dstorage_codec.h"
#include "blackwall/io/streaming_pagefault.h"
#include "blackwall/runtime/boot_trace.h"

namespace {

// The console's lossless codecs (BCPack, GDeflate, zlib) and the shim's own
// packet codec, shared with the guest COM objects in `dstorage_guest.cpp`.
namespace bwio = blackwall::io;

constexpr int32_t kS_OK = 0;
constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_FAIL = static_cast<int32_t>(0x80004005u);
constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001u);
constexpr int32_t kE_HANDLE = static_cast<int32_t>(0x80070006u);
constexpr int32_t kE_OUTOFMEMORY = static_cast<int32_t>(0x8007000Eu);
constexpr int32_t kE_DSTORAGE_FILE_NOT_FOUND = static_cast<int32_t>(0x80070002u);
constexpr int32_t kE_DSTORAGE_BUFFER_TOO_SMALL = static_cast<int32_t>(0x8007007Au);

uint32_t ReadU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

struct FileObject {
    bool is_xvd = false;
    std::string path;
    uint64_t size = 0;
    // The factory that opened the file: its streaming budget is what the
    // file's demand-paged reader runs with.
    uint64_t factory = 0;
    blackwall::XvdContainer xvd;
};

struct StatusArrayObject {
    std::mutex mu;
    std::string name;
    std::vector<uint8_t> completed;
    std::vector<int32_t> hresults;
};

enum class QueueItemKind {
    kRequest,
    kSignal,
    kStatus,
};

struct QueueItem {
    QueueItemKind kind = QueueItemKind::kRequest;
    DSTORAGE_REQUEST req{};
    std::string req_name;
    uint64_t* fence_ptr = nullptr;
    uint64_t fence_val = 0;
    DSTORAGE_SIGNAL_CALLBACK callback = nullptr;
    void* callback_ctx = nullptr;
    uint64_t status_array = 0;
    uint32_t status_index = 0;
    bool cancelled = false;
};

struct QueueObject {
    DSTORAGE_QUEUE_DESC desc{};
    std::string name;
    uint64_t factory = 0;
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable idle_cv;
    std::condition_variable space_cv;
    std::deque<QueueItem> entries;
    std::size_t submitted_count = 0;  // Only this prefix is visible to the worker.
    bool stop = false;
    bool busy = false;
    DSTORAGE_ERROR_RECORD error_record{};
    int32_t last_batch_hr = kS_OK;
    // What the queue has moved; issue #404 shards these 16 ways so the worker
    // updates them without the queue mutex and a stats read sums them lock-free.
    blackwall::ShardedCounter<16> bytes_read;
    blackwall::ShardedCounter<16> requests_completed;
    blackwall::ShardedCounter<16> requests_failed;
    std::thread worker;
    std::thread::id worker_id;
};

// The factory's streaming budget, shared by every XVD its files stream from.
struct FactoryObject {
    DSTORAGE_STREAMING_CONFIG streaming{};
};

// The streaming budget a factory opens with.
constexpr uint32_t kDefaultStreamingResidentPages =
    blackwall::io::StreamingPageFaultTracker::kDefaultResidentPages;
constexpr uint32_t kDefaultStreamingReadaheadPages =
    blackwall::io::StreamingPageFaultTracker::kDefaultReadaheadPages;

// Applies a factory's streaming budget to one XVD-backed stream.
void ApplyStreamingConfig(const FactoryObject& factory, blackwall::XvdContainer& xvd) {
    blackwall::io::StreamingPageFaultTracker& pages = xvd.StreamingPages();
    pages.Configure(factory.streaming.ResidentPages, factory.streaming.ReadaheadPages);
}

struct DStorageState {
    std::mutex mu;
    DSTORAGE_CONFIGURATION config{};
    uint64_t next_handle = 1;
    std::unordered_map<uint64_t, FactoryObject> factories;
    std::unordered_map<uint64_t, std::shared_ptr<FileObject>> files;
    std::unordered_map<uint64_t, std::shared_ptr<StatusArrayObject>> status_arrays;
    std::unordered_map<uint64_t, std::shared_ptr<QueueObject>> queues;
};

DStorageState& State() {
    static DStorageState s;
    return s;
}

void SubmitLocked(QueueObject& q) {
    if (q.submitted_count == q.entries.size()) return;
    q.submitted_count = q.entries.size();
    q.cv.notify_one();
}

int32_t EnqueueItem(QueueObject& q, QueueItem item) {
    std::unique_lock<std::mutex> lock(q.mu);
    const auto capacity = q.desc.Capacity;
    const auto has_room = [&]() {
        return capacity == 0 || q.entries.size() + static_cast<std::size_t>(q.busy) < capacity;
    };
    // A signal callback runs on this worker and cannot wait for it to retire an entry.
    if (!q.stop && !has_room() && std::this_thread::get_id() == q.worker_id) {
        return kE_FAIL;
    }
    q.space_cv.wait(lock, [&]() { return q.stop || has_room(); });
    if (q.stop) return kE_HANDLE;

    q.entries.push_back(std::move(item));
    const auto staged_count = q.entries.size() - q.submitted_count;
    if (capacity != 0 && staged_count >= (capacity + 1u) / 2u) {
        SubmitLocked(q);
    }
    return kS_OK;
}

int32_t ExecuteRequest(const DSTORAGE_REQUEST& req, uint64_t* out_bytes_read) {
    if (!req.DestinationMemory || req.DestinationSize == 0) {
        return kE_INVALIDARG;
    }
    if (out_bytes_read) *out_bytes_read = 0;

    std::vector<uint8_t> raw;
    if (req.SourceType == DSTORAGE_REQUEST_SOURCE_FILE) {
        std::shared_ptr<FileObject> file;
        {
            std::lock_guard<std::mutex> lk(State().mu);
            auto it = State().files.find(req.SourceFileHandle);
            if (it == State().files.end()) return kE_HANDLE;
            file = it->second;
        }
        if (req.SourceFileOffset > file->size ||
            req.SourceSize > file->size - req.SourceFileOffset) {
            return kE_INVALIDARG;
        }
        if (file->is_xvd) {
            // An XVD-backed read is demand-paged: the 4 KiB pages of the range
            // are faulted in through the file's tracker, and the ones that are
            // still resident are served without reading the image again.
            auto st = file->xvd.ReadUserDataStreamed(req.SourceFileOffset, req.SourceSize, raw);
            if (!st.ok()) return kE_FAIL;
        } else {
            raw.resize(req.SourceSize);
            std::ifstream ifs(file->path, std::ios::binary);
            if (!ifs) return kE_DSTORAGE_FILE_NOT_FOUND;
            ifs.seekg(static_cast<std::streamoff>(req.SourceFileOffset), std::ios::beg);
            ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(req.SourceSize));
            if (static_cast<uint32_t>(ifs.gcount()) != req.SourceSize) return kE_FAIL;
        }
    } else if (req.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY) {
        if (!req.SourceMemory) return kE_INVALIDARG;
        raw.resize(req.SourceSize);
        if (req.SourceSize > 0) {
            std::memcpy(raw.data(), req.SourceMemory, req.SourceSize);
        }
    } else {
        return kE_INVALIDARG;
    }

    if (out_bytes_read) *out_bytes_read = raw.size();
    if (req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_NONE) {
        if (raw.size() > req.DestinationSize) {
            return kE_DSTORAGE_BUFFER_TOO_SMALL;
        }
        if (!raw.empty()) {
            std::memcpy(req.DestinationMemory, raw.data(), raw.size());
        }
        return kS_OK;
    }

    if (req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_LZ_RLE ||
        req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE ||
        req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_BCPACK) {
        uint32_t out_sz = 0;
        return DStorageDecompressBuffer(
            req.CompressionFormat,
            raw.data(),
            static_cast<uint32_t>(raw.size()),
            req.DestinationMemory,
            req.DestinationSize,
            &out_sz);
    }

    return kE_NOTIMPL;
}

void QueueWorkerLoop(std::shared_ptr<QueueObject> q) {
    for (;;) {
        QueueItem item;
        {
            std::unique_lock<std::mutex> lk(q->mu);
            q->cv.wait(lk, [&]() { return q->stop || q->submitted_count != 0; });
            if (q->submitted_count == 0) {
                return;
            }
            item = std::move(q->entries.front());
            q->entries.pop_front();
            --q->submitted_count;
            q->busy = true;
        }

        if (item.kind == QueueItemKind::kRequest) {
            // Cancelled requests retire in queue order without recording a failure.
            uint64_t bytes_read = 0;
            const int32_t hr = item.cancelled ? kS_OK : ExecuteRequest(item.req, &bytes_read);
            if (hr >= 0) {
                q->requests_completed.Increment();
                q->bytes_read.Add(bytes_read);
            } else {
                q->requests_failed.Increment();
            }
            if (hr < 0) {
                std::lock_guard<std::mutex> lk(q->mu);
                if (q->error_record.FailureCount == 0) {
                    q->error_record.FirstFailureHResult = hr;
                    q->error_record.CommandType = 1;
                    std::memset(q->error_record.FailedRequestName, 0, sizeof(q->error_record.FailedRequestName));
                    std::strncpy(
                        q->error_record.FailedRequestName,
                        item.req_name.c_str(),
                        sizeof(q->error_record.FailedRequestName) - 1);
                }
                q->error_record.FailureCount++;
                q->last_batch_hr = hr;
            }
        } else if (item.kind == QueueItemKind::kSignal) {
            if (item.fence_ptr) {
                *item.fence_ptr = item.fence_val;
            }
            if (item.callback) {
                item.callback(item.fence_val, item.callback_ctx);
            }
        } else if (item.kind == QueueItemKind::kStatus) {
            std::shared_ptr<StatusArrayObject> arr;
            {
                std::lock_guard<std::mutex> lk(State().mu);
                auto it = State().status_arrays.find(item.status_array);
                if (it != State().status_arrays.end()) arr = it->second;
            }
            int32_t batch_hr = kS_OK;
            {
                std::lock_guard<std::mutex> lk(q->mu);
                batch_hr = q->last_batch_hr;
                q->last_batch_hr = kS_OK;
            }
            if (arr) {
                std::lock_guard<std::mutex> lk(arr->mu);
                if (item.status_index < arr->completed.size()) {
                    arr->hresults[item.status_index] = batch_hr;
                    arr->completed[item.status_index] = 1;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(q->mu);
            q->busy = false;
            if (q->submitted_count == 0) {
                q->idle_cv.notify_all();
            }
        }
        q->space_cv.notify_one();
    }
}

}  // namespace

extern "C" {

int32_t DStorageSetConfiguration(const DSTORAGE_CONFIGURATION* config) {
    if (!config) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    State().config = *config;
    return kS_OK;
}

int32_t DStorageGetConfiguration(DSTORAGE_CONFIGURATION* out_config) {
    if (!out_config) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    *out_config = State().config;
    return kS_OK;
}

int32_t DStorageGetFactory(uint64_t* out_factory) {
    if (!out_factory) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    FactoryObject factory;
    factory.streaming.ResidentPages = kDefaultStreamingResidentPages;
    factory.streaming.ReadaheadPages = kDefaultStreamingReadaheadPages;
    factory.streaming.Reserved[0] = 0;
    factory.streaming.Reserved[1] = 0;
    State().factories[h] = factory;
    *out_factory = h;
    return kS_OK;
}

int32_t DStorageDestroyFactory(uint64_t factory) {
    std::lock_guard<std::mutex> lk(State().mu);
    if (State().factories.erase(factory) == 0) return kE_HANDLE;
    return kS_OK;
}

int32_t DStorageOpenFile(uint64_t factory, const char* path, uint64_t* out_file) {
    if (!path || !out_file) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
    }

    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        // The shim opened this one itself, so the runner's own file hooks never
        // saw it: the trace records it here or not at all.
        blackwall::RecordBootShimFileOpened("dstorage", path, false, kE_DSTORAGE_FILE_NOT_FOUND);
        return kE_DSTORAGE_FILE_NOT_FOUND;
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        blackwall::RecordBootShimFileOpened("dstorage", path, false, kE_FAIL);
        return kE_FAIL;
    }
    blackwall::RecordBootShimFileOpened("dstorage", path, true, 0);

    auto obj = std::make_shared<FileObject>();
    obj->is_xvd = false;
    obj->path = path;
    obj->size = static_cast<uint64_t>(end_pos);
    obj->factory = factory;

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().files[h] = std::move(obj);
    *out_file = h;
    return kS_OK;
}

int32_t DStorageOpenXvdFile(uint64_t factory, const char* xvd_path, uint64_t* out_file) {
    if (!xvd_path || !out_file) return kE_INVALIDARG;
    FactoryObject factory_object;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().factories.find(factory);
        if (it == State().factories.end()) return kE_HANDLE;
        factory_object = it->second;
    }

    auto obj = std::make_shared<FileObject>();
    obj->is_xvd = true;
    obj->path = xvd_path;
    obj->factory = factory;
    auto st = obj->xvd.OpenFile(xvd_path);
    // The XVD open is the first thing a title's streaming layer does and it is
    // invisible to the loader: an XVD that is missing or whose header is refused
    // stalls bring-up with nothing on the trace unless it is recorded here.
    blackwall::RecordBootShimFileOpened("dstorage-xvd", xvd_path, st.ok(),
                                        st.ok() ? 0u : kE_FAIL);
    if (!st.ok()) return kE_FAIL;
    if (obj->xvd.Header().is_encrypted) return kE_NOTIMPL;
    obj->size = obj->xvd.Header().user_data_length;
    ApplyStreamingConfig(factory_object, obj->xvd);

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().files[h] = std::move(obj);
    *out_file = h;
    return kS_OK;
}

int32_t DStorageSetStreamingConfiguration(
    uint64_t factory,
    const DSTORAGE_STREAMING_CONFIG* config) {
    if (!config) return kE_INVALIDARG;
    std::vector<std::shared_ptr<FileObject>> streams;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().factories.find(factory);
        if (it == State().factories.end()) return kE_HANDLE;
        it->second.streaming = *config;
        for (const auto& entry : State().files) {
            if (entry.second->is_xvd && entry.second->factory == factory) {
                streams.push_back(entry.second);
            }
        }
        // The budget applies to the streams the factory already opened.
        for (const auto& stream : streams) {
            ApplyStreamingConfig(it->second, stream->xvd);
        }
    }
    return kS_OK;
}

int32_t DStorageGetPageFaultStats(uint64_t factory, DSTORAGE_PAGEFAULT_STATS* out_stats) {
    if (!out_stats) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;

    DSTORAGE_PAGEFAULT_STATS total{};
    for (const auto& entry : State().files) {
        const FileObject& file = *entry.second;
        if (!file.is_xvd || file.factory != factory) continue;
        const blackwall::io::StreamingPageFaultStats stats = file.xvd.StreamingPages().Stats();
        total.Requests += stats.requests;
        total.PagesRequested += stats.pages_requested;
        total.PageFaults += stats.page_faults;
        total.ResidentHits += stats.resident_hits;
        total.ReadaheadPages += stats.readahead_pages;
        total.Evictions += stats.evictions;
        total.BytesFaulted += stats.bytes_faulted;
        total.ResidentPages += stats.resident_pages;
        total.PeakResidentPages += stats.peak_resident_pages;
    }
    *out_stats = total;
    return kS_OK;
}

int32_t DStorageGetStats(uint64_t factory, DSTORAGE_STATS* out_stats) {
    if (!out_stats) return kE_INVALIDARG;
    std::vector<std::shared_ptr<QueueObject>> queues;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
        for (const auto& entry : State().queues) {
            if (entry.second->factory == factory) queues.push_back(entry.second);
        }
    }

    DSTORAGE_STATS total{};
    for (const auto& queue : queues) {
        total.BytesRead += queue->bytes_read.Value();
        total.RequestsCompleted += queue->requests_completed.Value();
        total.RequestsFailed += queue->requests_failed.Value();
        std::lock_guard<std::mutex> lk(queue->mu);
        if (queue->busy || queue->submitted_count != 0) {
            total.BusyQueues++;
        }
    }
    *out_stats = total;
    return kS_OK;
}

int32_t DStorageCloseFile(uint64_t file) {
    std::lock_guard<std::mutex> lk(State().mu);
    return State().files.erase(file) ? kS_OK : kE_HANDLE;
}

int32_t DStorageGetFileSize(uint64_t file, uint64_t* out_size) {
    if (!out_size) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().files.find(file);
    if (it == State().files.end()) return kE_HANDLE;
    *out_size = it->second->size;
    return kS_OK;
}

int32_t DStorageCreateQueue(
    uint64_t factory,
    const DSTORAGE_QUEUE_DESC* desc,
    uint64_t* out_queue) {
    if (!desc || !out_queue) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
    }

    auto q = std::make_shared<QueueObject>();
    q->desc = *desc;
    q->factory = factory;
    if (desc->Name) q->name = desc->Name;
    q->worker = std::thread(QueueWorkerLoop, q);
    q->worker_id = q->worker.get_id();

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().queues[h] = std::move(q);
    *out_queue = h;
    return kS_OK;
}

int32_t DStorageDestroyQueue(uint64_t queue) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = std::move(it->second);
        State().queues.erase(it);
    }
    {
        std::lock_guard<std::mutex> lk(q->mu);
        q->stop = true;
    }
    q->cv.notify_all();
    q->space_cv.notify_all();
    if (q->worker.joinable()) {
        q->worker.join();
    }
    return kS_OK;
}

int32_t DStorageEnqueueRequest(uint64_t queue, const DSTORAGE_REQUEST* request) {
    if (!request) return kE_INVALIDARG;
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    QueueItem item;
    item.kind = QueueItemKind::kRequest;
    item.req = *request;
    if (request->Name) item.req_name = request->Name;
    return EnqueueItem(*q, std::move(item));
}

int32_t DStorageEnqueueSignal(
    uint64_t queue,
    uint64_t* fence_value_ptr,
    uint64_t value,
    DSTORAGE_SIGNAL_CALLBACK callback,
    void* context) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    QueueItem item;
    item.kind = QueueItemKind::kSignal;
    item.fence_ptr = fence_value_ptr;
    item.fence_val = value;
    item.callback = callback;
    item.callback_ctx = context;
    return EnqueueItem(*q, std::move(item));
}

int32_t DStorageEnqueueStatus(uint64_t queue, uint64_t status_array, uint32_t index) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        if (State().status_arrays.find(status_array) == State().status_arrays.end()) return kE_HANDLE;
        q = it->second;
    }
    QueueItem item;
    item.kind = QueueItemKind::kStatus;
    item.status_array = status_array;
    item.status_index = index;
    return EnqueueItem(*q, std::move(item));
}

int32_t DStorageSubmit(uint64_t queue) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::lock_guard<std::mutex> lk(q->mu);
    if (q->stop) return kE_HANDLE;
    SubmitLocked(*q);
    return kS_OK;
}

int32_t DStorageWaitForIdle(uint64_t queue, uint32_t timeout_ms) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::unique_lock<std::mutex> lk(q->mu);
    auto pred = [&]() { return !q->busy && q->submitted_count == 0; };
    if (timeout_ms == 0xFFFFFFFFu) {
        q->idle_cv.wait(lk, pred);
        return kS_OK;
    }
    const bool done = q->idle_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
    return done ? kS_OK : kE_FAIL;
}

int32_t DStorageCancelRequestsWithTag(uint64_t queue, uint64_t mask, uint64_t value) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::lock_guard<std::mutex> lk(q->mu);
    for (auto& item : q->entries) {
        if (item.kind == QueueItemKind::kRequest && (item.req.CancellationTag & mask) == value) {
            item.cancelled = true;
        }
    }
    return kS_OK;
}

int32_t DStorageCreateStatusArray(
    uint64_t factory,
    uint32_t capacity,
    const char* name,
    uint64_t* out_status_array) {
    if (capacity == 0 || !out_status_array) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
    }
    auto arr = std::make_shared<StatusArrayObject>();
    if (name) arr->name = name;
    arr->completed.assign(capacity, 0);
    arr->hresults.assign(capacity, kS_OK);

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().status_arrays[h] = std::move(arr);
    *out_status_array = h;
    return kS_OK;
}

int32_t DStorageDestroyStatusArray(uint64_t status_array) {
    std::lock_guard<std::mutex> lk(State().mu);
    return State().status_arrays.erase(status_array) ? kS_OK : kE_HANDLE;
}

uint32_t DStorageIsStatusComplete(uint64_t status_array, uint32_t index) {
    std::shared_ptr<StatusArrayObject> arr;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().status_arrays.find(status_array);
        if (it == State().status_arrays.end()) return 0;
        arr = it->second;
    }
    std::lock_guard<std::mutex> lk(arr->mu);
    if (index >= arr->completed.size()) return 0;
    return arr->completed[index] ? 1u : 0u;
}

int32_t DStorageGetStatusHResult(uint64_t status_array, uint32_t index) {
    std::shared_ptr<StatusArrayObject> arr;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().status_arrays.find(status_array);
        if (it == State().status_arrays.end()) return kE_HANDLE;
        arr = it->second;
    }
    std::lock_guard<std::mutex> lk(arr->mu);
    if (index >= arr->hresults.size()) return kE_INVALIDARG;
    return arr->hresults[index];
}

int32_t DStorageRetrieveErrorRecord(uint64_t queue, DSTORAGE_ERROR_RECORD* out_record) {
    if (!out_record) return kE_INVALIDARG;
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::lock_guard<std::mutex> lk(q->mu);
    *out_record = q->error_record;
    q->error_record = {};
    return kS_OK;
}

int32_t DStorageCompressBuffer(
    uint8_t format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_compressed_size) {
    if (format == DSTORAGE_COMPRESSION_FORMAT_NONE) {
        if (!out_compressed_size) return kE_INVALIDARG;
        *out_compressed_size = src_size;
        if (!dst || dst_capacity < src_size) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        if (src_size > 0 && src) std::memcpy(dst, src, src_size);
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_BCPACK) {
        if (!src || !out_compressed_size) return kE_INVALIDARG;
        const uint32_t block_size = ((src_size % 16u) == 0u) ? 16u : (((src_size % 8u) == 0u) ? 8u : 1u);
        std::vector<uint8_t> transposed(src_size);
        const uint32_t num_blocks = src_size / block_size;
        for (uint32_t b = 0; b < num_blocks; ++b) {
            for (uint32_t lane = 0; lane < block_size; ++lane) {
                transposed[static_cast<size_t>(lane) * num_blocks + b] =
                    static_cast<const uint8_t*>(src)[static_cast<size_t>(b) * block_size + lane];
            }
        }
        std::vector<uint8_t> inner;
        const blackwall::Status packed =
            bwio::DsEncodePacketRle(transposed.data(), src_size, inner);
        if (!packed.ok()) return kE_FAIL;
        const uint32_t inner_sz = static_cast<uint32_t>(inner.size());
        const uint32_t total = 12u + inner_sz;
        *out_compressed_size = total;
        if (!dst || dst_capacity < total) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        auto* out = static_cast<uint8_t*>(dst);
        out[0] = 'B'; out[1] = 'C'; out[2] = 'P'; out[3] = 'K';
        out[4] = static_cast<uint8_t>(block_size & 0xFFu);
        out[5] = static_cast<uint8_t>((block_size >> 8) & 0xFFu);
        out[6] = 0; out[7] = 0;
        std::memcpy(out + 8, &src_size, 4);
        std::memcpy(out + 12, inner.data(), inner_sz);
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_LZ_RLE ||
        format == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE) {
        if (!out_compressed_size) return kE_INVALIDARG;
        std::vector<uint8_t> packed;
        const blackwall::Status status =
            bwio::DsEncodePacketRle(static_cast<const uint8_t*>(src), src_size, packed);
        if (!status.ok()) return kE_INVALIDARG;
        *out_compressed_size = static_cast<uint32_t>(packed.size());
        if (!dst || dst_capacity < packed.size()) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        std::memcpy(dst, packed.data(), packed.size());
        return kS_OK;
    }
    return kE_NOTIMPL;
}

int32_t DStorageDecompressBuffer(
    uint8_t format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_decompressed_size) {
    if (format == DSTORAGE_COMPRESSION_FORMAT_NONE) {
        if (!out_decompressed_size) return kE_INVALIDARG;
        *out_decompressed_size = src_size;
        if (!dst || dst_capacity < src_size) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        if (src_size > 0 && src) std::memcpy(dst, src, src_size);
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_BCPACK) {
        const auto* bytes = static_cast<const uint8_t*>(src);
        if (!bytes || src_size < 12u || !out_decompressed_size) return kE_INVALIDARG;
        // The 'BCPK' container states the uncompressed size, so a destination
        // too small for it answers with the size it needed.
        const uint32_t expected = ReadU32Le(bytes + 8);
        *out_decompressed_size = expected;
        if (!dst || dst_capacity < expected) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        std::vector<uint8_t> blocks;
        const blackwall::Status status =
            bwio::DsDecodeBcPackSource(bytes[7], bytes, src_size, dst_capacity, blocks);
        if (!status.ok()) return kE_FAIL;
        if (!blocks.empty()) std::memcpy(dst, blocks.data(), blocks.size());
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE ||
        format == DSTORAGE_COMPRESSION_FORMAT_LZ_RLE) {
        if (!out_decompressed_size) return kE_INVALIDARG;
        const auto* bytes = static_cast<const uint8_t*>(src);
        const bwio::DsCompression kind = format == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE
                                             ? bwio::DsCompression::kGDeflate
                                             : bwio::DsCompression::kLzRle;
        std::vector<uint8_t> decoded;
        const blackwall::Status status =
            bwio::DsDecodeSource(kind, 0, bytes, src_size, dst_capacity, decoded);
        if (!status.ok()) return kE_FAIL;
        *out_decompressed_size = static_cast<uint32_t>(decoded.size());
        if (!dst || dst_capacity < decoded.size()) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        if (!decoded.empty()) std::memcpy(dst, decoded.data(), decoded.size());
        return kS_OK;
    }
    return kE_NOTIMPL;
}

int32_t DStorageDecompressBcPack(
    uint8_t bc_format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_decompressed_size) {
    if (!src || !out_decompressed_size) return kE_INVALIDARG;
    uint32_t block_count = 0;
    if (!bwio::DsBcPackBlockCount(bc_format, dst_capacity, &block_count)) return kE_INVALIDARG;
    std::vector<uint8_t> blocks;
    const blackwall::Status status =
        bwio::DsDecodeBcPack(bc_format, static_cast<const uint8_t*>(src), src_size, block_count, blocks);
    if (!status.ok()) return kE_FAIL;
    if (blocks.size() > dst_capacity) return kE_DSTORAGE_BUFFER_TOO_SMALL;
    if (!blocks.empty()) std::memcpy(dst, blocks.data(), blocks.size());
    *out_decompressed_size = static_cast<uint32_t>(blocks.size());
    return kS_OK;
}

}  // extern "C"
