// Copyright 2024 Bloomberg Finance L.P.
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef INCLUDED_BMQP_BLOBPOOLUTIL
#define INCLUDED_BMQP_BLOBPOOLUTIL

//@PURPOSE: Provide a mechanism to build Blob shared pointer pools compatible
//  with event builders used in BlazingMQ.
//
//@CLASSES:
//  bmqp::BlobPoolUtil: mechanism to build bdlbb::Blob shared pointer pool.
//  bmqp::BlobPoolSource: thread-safe source of named `bmqp::BlobPool`s.
//
//@DESCRIPTION:
//

// BMQ
#include <bmqma_countingallocatorstore.h>
#include <bmqp_blobpool.h>

// BDE
#include <bdlbb_blob.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_string_view.h>
#include <bsl_unordered_map.h>
#include <bslma_allocator.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bslmt_mutex.h>
#include <bsls_keyword.h>

namespace BloombergLP {
namespace bmqp {

// TODO(678098): remove in the next PR
struct BlobPoolUtil {
    // PUBLIC TYPES

    /// Pool of shared pointers to Blobs
    typedef BlobPool::PoolType BlobSpPool;

    /// Shared pointer to the pool of shared pointers to Blobs
    typedef bsl::shared_ptr<BlobSpPool> BlobSpPoolSp;

    /// Shared pointer to a `BlobPool`
    typedef bsl::shared_ptr<BlobPool> BlobPoolSp;

    // CLASS METHODS

    /// Create a pool of shared pointers to blobs, using the specified
    /// `blobBufferFactory_p`, and return it as a shared pointer.
    /// Use the optionally specified `allocator` for memory allocations.
    static BlobSpPoolSp
    createBlobPool(bdlbb::BlobBufferFactory* blobBufferFactory_p,
                   bslma::Allocator*         allocator = 0);
};

// ====================
// class BlobPoolSource
// ====================

/// @brief Thread-safe source of `BlobPool` objects identified by name,
///        keeping every created pool alive for its own lifetime.
///
/// The blob buffer memory of the pools grows by chunks of constant size.
///
/// The pools use memory owned by the source, so the source must outlive
/// every pool it returns and every blob and blob buffer from these pools.
class BlobPoolSource {
  private:
    // PRIVATE TYPES
    typedef bsl::unordered_map<bsl::string, BlobPoolUtil::BlobPoolSp>
        BlobPoolMap;

    // DATA

    /// Size of each blob buffer, in bytes, for the created pools.
    size_t d_bufferSize;

    /// Protects `d_allocators` and `d_blobPools`.
    bslmt::Mutex d_mutex;

    /// Allocators of the created pools, one per pool name.
    bmqma::CountingAllocatorStore d_allocators;

    /// The created pools, by name.
    BlobPoolMap d_blobPools;

  private:
    // NOT IMPLEMENTED
    BlobPoolSource(const BlobPoolSource&) BSLS_KEYWORD_DELETED;
    BlobPoolSource& operator=(const BlobPoolSource&) BSLS_KEYWORD_DELETED;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(BlobPoolSource, bslma::UsesBslmaAllocator)

    // CREATORS

    /// @brief Create an object creating pools with blob buffers of
    ///        `bufferSize` bytes.
    ///
    /// @param bufferSize The size of each blob buffer, in bytes.
    /// @param allocator  The allocator to use, or the default one if null.
    explicit BlobPoolSource(size_t            bufferSize,
                            bslma::Allocator* allocator = 0);

    /// @brief Destroy this object and its pools.  The behavior is undefined
    ///        if a pool or a blob from a pool is still in use.
    ~BlobPoolSource();

    // MANIPULATORS

    /// @brief Return the blob pool with the `name`, creating it if needed.
    ///
    /// @param name The name of the blob pool.
    ///
    /// @return The blob pool with the `name`, which must not outlive this
    ///         object.
    ///
    /// THREAD: This method is thread-safe.
    BlobPoolUtil::BlobPoolSp getBlobPool(bsl::string_view name);
};

}  // close package namespace
}  // close enterprise namespace

#endif
