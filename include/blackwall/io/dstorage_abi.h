// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_DSTORAGE)
#    define BLACKWALL_DSTORAGE_API __declspec(dllexport)
#  else
#    define BLACKWALL_DSTORAGE_API __declspec(dllimport)
#  endif
#else
#  define BLACKWALL_DSTORAGE_API __attribute__((visibility("default")))
#endif

extern "C" {

enum DSTORAGE_REQUEST_SOURCE_TYPE : uint32_t {
    DSTORAGE_REQUEST_SOURCE_FILE = 0,
    DSTORAGE_REQUEST_SOURCE_MEMORY = 1,
};

enum DSTORAGE_REQUEST_DESTINATION_TYPE : uint32_t {
    DSTORAGE_REQUEST_DESTINATION_MEMORY = 0,
    DSTORAGE_REQUEST_DESTINATION_BUFFER = 1,
    DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION = 2,
};

enum DSTORAGE_PRIORITY : int8_t {
    DSTORAGE_PRIORITY_LOW = -1,
    DSTORAGE_PRIORITY_NORMAL = 0,
    DSTORAGE_PRIORITY_HIGH = 1,
    DSTORAGE_PRIORITY_REALTIME = 2,
};

enum DSTORAGE_COMPRESSION_FORMAT : uint8_t {
    DSTORAGE_COMPRESSION_FORMAT_NONE = 0,
    DSTORAGE_COMPRESSION_FORMAT_GDEFLATE = 1,
    DSTORAGE_COMPRESSION_FORMAT_BCPACK = 2,
    DSTORAGE_COMPRESSION_FORMAT_LZ_RLE = 0x80,
};

struct DSTORAGE_CONFIGURATION {
    uint32_t NumSubmitThreads;
    int32_t NumBuiltInCpuDecompressionThreads;
    uint32_t ForceMappingLayer;
    uint32_t DisableBypassIO;
    uint32_t DisableTelemetry;
    uint32_t DisableGpuDecompressionMetacommand;
    uint32_t DisableGpuDecompression;
};

struct DSTORAGE_QUEUE_DESC {
    uint32_t SourceType;
    uint16_t Capacity;
    int8_t Priority;
    uint8_t Reserved;
    const char* Name;
};

struct DSTORAGE_REQUEST {
    uint32_t SourceType;
    uint32_t DestinationType;
    uint8_t CompressionFormat;
    uint8_t Reserved[3];
    // Source
    uint64_t SourceFileHandle;
    uint64_t SourceFileOffset;
    const void* SourceMemory;
    uint32_t SourceSize;
    // Destination
    void* DestinationMemory;
    uint32_t DestinationSize;
    uint32_t UncompressedSize;
    // Metadata
    uint64_t CancellationTag;
    const char* Name;
};

struct DSTORAGE_ERROR_RECORD {
    uint32_t FailureCount;
    int32_t FirstFailureHResult;
    uint32_t CommandType;
    uint32_t Reserved;
    char FailedRequestName[64];
};

// What a factory's queues have moved.
struct DSTORAGE_STATS {
    // The source bytes of the requests that completed.
    uint64_t BytesRead;
    // The requests that completed, and those that failed.
    uint64_t RequestsCompleted;
    uint64_t RequestsFailed;
    // The queues of the factory that still hold submitted work.
    uint32_t BusyQueues;
    uint32_t Reserved;
};

// The streaming budget of a factory: how many of a stream's 4 KiB pages stay
// resident and how many pages a fault reads ahead.
struct DSTORAGE_STREAMING_CONFIG {
    uint32_t ResidentPages;
    uint32_t ReadaheadPages;
    uint32_t Reserved[2];
};

// The demand-paged counters a factory's XVD-backed streams report.
struct DSTORAGE_PAGEFAULT_STATS {
    uint64_t Requests;
    uint64_t PagesRequested;
    uint64_t PageFaults;
    uint64_t ResidentHits;
    uint64_t ReadaheadPages;
    uint64_t Evictions;
    uint64_t BytesFaulted;
    uint64_t ResidentPages;
    uint64_t PeakResidentPages;
};

typedef void (*DSTORAGE_SIGNAL_CALLBACK)(uint64_t value, void* context);

BLACKWALL_DSTORAGE_API int32_t DStorageSetConfiguration(const DSTORAGE_CONFIGURATION* config);
// Reads back the configuration the shim is running with.
BLACKWALL_DSTORAGE_API int32_t DStorageGetConfiguration(DSTORAGE_CONFIGURATION* out_config);
BLACKWALL_DSTORAGE_API int32_t DStorageGetFactory(uint64_t* out_factory);
BLACKWALL_DSTORAGE_API int32_t DStorageDestroyFactory(uint64_t factory);

BLACKWALL_DSTORAGE_API int32_t DStorageOpenFile(
    uint64_t factory,
    const char* path,
    uint64_t* out_file);
BLACKWALL_DSTORAGE_API int32_t DStorageOpenXvdFile(
    uint64_t factory,
    const char* xvd_path,
    uint64_t* out_file);
BLACKWALL_DSTORAGE_API int32_t DStorageCloseFile(uint64_t file);
BLACKWALL_DSTORAGE_API int32_t DStorageGetFileSize(uint64_t file, uint64_t* out_size);

// The streaming budget of the XVD-backed streams a factory opens.  A smaller
// budget evicts the least recently used pages of the streams already open; a
// read-ahead of zero faults in only the pages a request names.
BLACKWALL_DSTORAGE_API int32_t DStorageSetStreamingConfiguration(
    uint64_t factory,
    const DSTORAGE_STREAMING_CONFIG* config);
// The demand-paged counters of the factory's XVD-backed streams: the pages the
// requests named, the ones that had to be read, the ones already resident, the
// read-ahead and the evictions.  The counters are deterministic for a request
// sequence.
BLACKWALL_DSTORAGE_API int32_t DStorageGetPageFaultStats(
    uint64_t factory,
    DSTORAGE_PAGEFAULT_STATS* out_stats);
// What the factory's queues have moved.
BLACKWALL_DSTORAGE_API int32_t DStorageGetStats(uint64_t factory, DSTORAGE_STATS* out_stats);

BLACKWALL_DSTORAGE_API int32_t DStorageCreateQueue(
    uint64_t factory,
    const DSTORAGE_QUEUE_DESC* desc,
    uint64_t* out_queue);
BLACKWALL_DSTORAGE_API int32_t DStorageDestroyQueue(uint64_t queue);

BLACKWALL_DSTORAGE_API int32_t DStorageEnqueueRequest(
    uint64_t queue,
    const DSTORAGE_REQUEST* request);
BLACKWALL_DSTORAGE_API int32_t DStorageEnqueueSignal(
    uint64_t queue,
    uint64_t* fence_value_ptr,
    uint64_t value,
    DSTORAGE_SIGNAL_CALLBACK callback,
    void* context);
BLACKWALL_DSTORAGE_API int32_t DStorageEnqueueStatus(
    uint64_t queue,
    uint64_t status_array,
    uint32_t index);
BLACKWALL_DSTORAGE_API int32_t DStorageSubmit(uint64_t queue);
BLACKWALL_DSTORAGE_API int32_t DStorageWaitForIdle(uint64_t queue, uint32_t timeout_ms);
BLACKWALL_DSTORAGE_API int32_t DStorageCancelRequestsWithTag(
    uint64_t queue,
    uint64_t mask,
    uint64_t value);

BLACKWALL_DSTORAGE_API int32_t DStorageCreateStatusArray(
    uint64_t factory,
    uint32_t capacity,
    const char* name,
    uint64_t* out_status_array);
BLACKWALL_DSTORAGE_API int32_t DStorageDestroyStatusArray(uint64_t status_array);
BLACKWALL_DSTORAGE_API uint32_t DStorageIsStatusComplete(uint64_t status_array, uint32_t index);
BLACKWALL_DSTORAGE_API int32_t DStorageGetStatusHResult(uint64_t status_array, uint32_t index);
BLACKWALL_DSTORAGE_API int32_t DStorageRetrieveErrorRecord(
    uint64_t queue,
    DSTORAGE_ERROR_RECORD* out_record);

// Built-in lossless compression / decompression (LZ-RLE / GDeflate-compat framing)
BLACKWALL_DSTORAGE_API int32_t DStorageCompressBuffer(
    uint8_t format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_compressed_size);
BLACKWALL_DSTORAGE_API int32_t DStorageDecompressBuffer(
    uint8_t format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_decompressed_size);

// Unpacks a BCPack stream: the console's lossless packing of BC1-BC7 block
// streams.  `bc_format` is the BC number (1, 3, 4, 5, 6 or 7) the blocks
// are of; the block count follows from the destination size.
BLACKWALL_DSTORAGE_API int32_t DStorageDecompressBcPack(
    uint8_t bc_format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_decompressed_size);

}  // extern "C"
